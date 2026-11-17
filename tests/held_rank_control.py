"""Removing rank publication or computing every shape must falsify its witness."""
import subprocess
import sys
for binary in sys.argv[1:]:
    for control, assertion in ((1, 'parser byte latches learned short over static long'),
                               (2, 'agreeing shapes never compute a shape')):
        result = subprocess.run([binary, str(control)], capture_output=True, text=True, timeout=15)
        assert result.returncode == 1 and assertion in result.stderr, (binary, control, result)
        print(f'PASS held rank control {binary} {control}: {assertion}')
