"""Serverless mode/image/atomic matrix and deliberately broken claim controls."""
import subprocess

cases = ('claims', 'placement', 'readonly', 'f1', 'f2', 'f4', 'f5', 'f6', 'f8')
for binary in ('atomic-survivors-unit', 'atomic-survivors-db0-unit'):
    for mode in ('1s', '2s'):
        for atomic in ('0', '1'):
            for case in (*cases, 'claims_legacy', 'claims_no_hold'):
                result = subprocess.run(
                    ['./build/' + binary, 'txnorder_' + case, mode, atomic],
                    capture_output=True, text=True)
                failure = case == 'claims_no_hold' or (case == 'claims_legacy' and mode == '1s')
                assert (result.returncode != 0) == failure, (
                    binary, mode, atomic, case, result.stdout, result.stderr)
                if failure:
                    message = ('claim union upgrades writes and retains SCAN hold'
                               if case == 'claims_legacy' else
                               'claim union upgrades writes and retains routed SCAN hold')
                    assert 'FAIL: ' + message in result.stderr, (result.stdout, result.stderr)
                print(binary, mode, atomic, case,
                      'expected FAIL' if failure else 'PASS', flush=True)
