#!/usr/bin/env python3
"""The same production fixture must fail when folding publishes nothing."""
import subprocess
import sys
for binary in sys.argv[1:]:
    result = subprocess.run([binary], capture_output=True, text=True)
    if result.returncode != 1 or 'learned slow shape picked after short' not in result.stderr:
        raise SystemExit(f'FAIL negative control {binary}: {result.returncode}\n{result.stdout}{result.stderr}')
    print(f'PASS negative control {binary}: no publication rejected')

for binary in ('build/reorderlearn-unit', 'build/reorderlearn-db0-unit'):
    for control, assertion in ((1, 'rare outlier must not flip point rank'), (2, 'unsampled tasks touch no cells'), (3, '2 us above eight times reference is short')):
        result = subprocess.run([binary, str(control)], capture_output=True, text=True)
        assert result.returncode == 1 and assertion in result.stderr, (binary, control, result)
        print(f'PASS learner negative control {binary} {control}: {assertion}')
