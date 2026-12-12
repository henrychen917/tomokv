#!/usr/bin/env python3
"""Gate adapter for the forced broad-route and partial-demotion schedules."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT=Path(__file__).resolve().parents[1]


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--case',choices=('broad','broad2','partial'),required=True)
    p.add_argument('--output',required=True);p.add_argument('--cores',default='0-7')
    p.add_argument('--build-cores',default='0-111')
    a=p.parse_args();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    split_tree=ROOT/'build/split-units'
    targets=[('release','build/strictorder-unit')]
    targets += [('asan','build/core-concurrency-mdbqsbr-asan'),('tsan','build/core-concurrency-mdbqsbr-tsan')]
    # The gate's build dependency owns these shared outputs. Partial diagnostics
    # may use prebuilt units only when make verifies every prerequisite is fresh.
    subprocess.run(['make','-C',str(ROOT),'-q',*[target for _,target in targets]],check=True)
    if a.case=='broad':
        # splitout: the 2s SWAPDB schedules need the split executors' boundary acknowledgement, which
        # only tomokv-split's objects carry: the default units skip those 16, the split tree's unit
        # (built by the gate job, never copied over the default one) runs all 2672.
        subprocess.run(['make','-C',str(split_tree),'TOMO_SPLIT_BUILD=1','TOMO_SPLIT_TREE=1','BUILD_ROOT=build',
                        '-q','build/strictorder-unit'],check=True)
        targets.append(('split-release','build/split-units/build/strictorder-unit'))
    rows=[]
    for flavor,target in targets:
        cmd=(['setarch','x86_64','-R'] if flavor=='tsan' else ['stdbuf','-oL'] if flavor.endswith('release') else [])+['taskset','-c',a.cores,str(ROOT/target),'rl12'+a.case]
        env={**os.environ,'LC_ALL':'C','ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1',
             'UBSAN_OPTIONS':'halt_on_error=1','TSAN_OPTIONS':'halt_on_error=1:exitcode=66'}
        with (out/(flavor+'.log')).open('w') as log:
            rc=subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT,env=env,timeout=600).returncode
        log=(out/(flavor+'.log')).read_text()
        expected={'partial':16,'broad':2672 if flavor=='split-release' else 2656,'broad2':134}[a.case]
        armed=log.count('ARMED rl12'+a.case+' ')
        with (ROOT/target).open('rb') as image: digest=hashlib.file_digest(image,'sha256').hexdigest()
        row=dict(flavor=flavor,status='PASS' if rc==0 and armed==expected else 'FAIL',returncode=rc,
                 armed=armed,expected=expected,argv=cmd,binary_sha256=digest,
                 log=str(out/(flavor+'.log')))
        rows.append(row);print(json.dumps(row),flush=True)
        (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
        if row['status']=='FAIL': return 1
    if a.case == 'broad2':
        for defect, variants, witness in [
            ('FLUSH', ('pipeline-PUBLISH', 'pipeline-EXEC'),
             'pipeline dispatches its entire synchronous prefix in one parse pass'),
            ('UNFINISHED', ('wake-read', 'wake-write'),
             'broad wake witness waits for the unfinished older command')]:
            directory = 'build/rl12broad2/negative-control-' + defect.lower()
            target = directory + '/unit'
            definition = 'TOMO_BROAD_ORDER_' + defect + '_NEGATIVE_CONTROL'
            cmd = ['taskset', '-c', a.build_cores, str(ROOT/'tools/split_units.sh'),
                   'build-local', '-f', 'Makefile', '-f', 'tests/rl12_broad.mk',
                   '-j24', 'RL12_BROAD_ROOT=' + directory,
                   'RL12_BROAD_DEF=' + definition, target]
            with (out/('negative-control-' + defect.lower() + '-build.log')).open('w') as log:
                subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)
            for mode, parser, local in [('1s', 'plain', 0), ('1s', 'r7', 0),
                                         ('1s', 'plain', 1), ('1s', 'r7', 1), ('2s', 'plain', 0)]:
                for atomic in (0, 1):
                    for variant in variants:
                        case = f'rl12broad2-{variant}-{mode}-{parser}-rl{local}-at{atomic}'
                        logfile = out/('negative-control-' + defect.lower() + '-' + case + '.log')
                        with logfile.open('w') as log:
                            rc = subprocess.run(['taskset', '-c', a.cores, str(split_tree/target), case],
                                                env={**os.environ, 'LC_ALL':'C'}, stdout=log,
                                                stderr=subprocess.STDOUT, timeout=30).returncode
                        detail = logfile.read_text()
                        assert rc == 1 and 'FAIL core concurrency: ' + witness in detail.splitlines(), (case, rc, detail)
                        row = dict(flavor='negative-control', case=case, status='PASS', returncode=rc,
                                   defect=definition, log=str(logfile))
                        rows.append(row); print(json.dumps(row), flush=True)
            (out/'result.json').write_text(json.dumps(rows, indent=2)+'\n')
    if a.case == 'broad':
        target = 'build/rl12tests/negative-control-broad/unit'
        cmd = ['taskset', '-c', a.build_cores, str(ROOT/'tools/split_units.sh'),
               'build-local', '-f', 'Makefile', '-f', 'tests/rl12_broad.mk', '-j24', target]
        with (out/'negative-control-build.log').open('w') as log:
            subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)
        for mode, parser, local in [('1s', 'plain', 0), ('1s', 'r7', 0),
                                     ('1s', 'plain', 1), ('1s', 'r7', 1), ('2s', 'plain', 0)]:
            for atomic in (0, 1):
                for older in (('read', 'write', 'demoted') if local else ('read', 'write')):
                    case = f'rl12broad-DBSIZE-{mode}-{parser}-rl{local}-at{atomic}-{older}-100'
                    logfile = out/('negative-control-' + case + '.log')
                    with logfile.open('w') as log:
                        rc = subprocess.run(['taskset', '-c', a.cores, str(split_tree/target), case],
                                            stdout=log, stderr=subprocess.STDOUT, timeout=30).returncode
                    detail = logfile.read_text()
                    assert rc == 1 and 'broad command cannot complete before the older conflicting command' in detail, (case, rc, detail)
                    row = dict(flavor='negative-control', case=case, status='PASS', returncode=rc,
                               defect='TOMO_BROAD_ORDER_NEGATIVE_CONTROL', log=str(logfile))
                    rows.append(row); print(json.dumps(row), flush=True)
        for route in ('SCAN', 'KEYS'):
            for mode, parser, local in [('1s', 'plain', 0), ('1s', 'r7', 0),
                                         ('1s', 'plain', 1), ('1s', 'r7', 1), ('2s', 'plain', 0)]:
                for atomic in (0, 1):
                    case = f'rl12broad-reverse-{route}-{mode}-{parser}-rl{local}-at{atomic}-read-100'
                    logfile = out/('negative-control-' + case + '.log')
                    with logfile.open('w') as log:
                        rc = subprocess.run(['taskset', '-c', a.cores, str(split_tree/target), case],
                                            stdout=log, stderr=subprocess.STDOUT, timeout=30).returncode
                    detail = logfile.read_text()
                    assert rc == 1 and 'unfinished broad route prevents every younger read/write admission' in detail, (case, rc, detail)
                    row = dict(flavor='negative-control', case=case, status='PASS', returncode=rc,
                               defect='TOMO_BROAD_ORDER_NEGATIVE_CONTROL', log=str(logfile))
                    rows.append(row); print(json.dumps(row), flush=True)
        for parser, local in [('plain', 0), ('r7', 0), ('plain', 1), ('r7', 1), ('split', 0)]:
            case = f'strictorder-busy-{parser}-rl{local}-so0'
            logfile = out/('negative-control-' + case + '.log')
            with logfile.open('w') as log:
                rc = subprocess.run(['taskset', '-c', a.cores, str(split_tree/target), case],
                                    stdout=log, stderr=subprocess.STDOUT, timeout=30).returncode
            assert rc == 1 and 'busy service preserves the broad command fence in both modes' in logfile.read_text(), (case, rc)
            row = dict(flavor='negative-control', case=case, status='PASS', returncode=rc,
                       defect='TOMO_BROAD_ORDER_NEGATIVE_CONTROL', log=str(logfile))
            rows.append(row); print(json.dumps(row), flush=True)
        (out/'result.json').write_text(json.dumps(rows, indent=2)+'\n')
    if a.case=='partial':
        target='build/rl12tests/negative-control-partial/unit'
        cmd=['taskset','-c',a.build_cores,'make','-C',str(ROOT),'-f','Makefile','-f',
             'tests/rl12_partial.mk','-j24',target]
        with (out/'negative-control-build.log').open('w') as log:
            subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT,check=True)
        with (out/'negative-control.log').open('w') as log:
            rc=subprocess.run(['stdbuf','-oL','taskset','-c',a.cores,str(ROOT/target),'rl12partial'],
                              stdout=log,stderr=subprocess.STDOUT,timeout=120).returncode
        detail=(out/'negative-control.log').read_text()
        assert rc==1 and 'parser creates interior lane tombstones' in detail, (rc,detail)
        assert detail.count('ARMED rl12partial ')==8, 'suffix/refusal controls must reach the tombstone witness'
        rows.append(dict(flavor='negative-control',status='PASS',returncode=rc,
                         defect='TOMO_RLKEY_NC_PLAN',expected_failure='interior tombstone selection assertion'))
        (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
        print(json.dumps(rows[-1]),flush=True)
    return 0


if __name__=='__main__':raise SystemExit(main())
