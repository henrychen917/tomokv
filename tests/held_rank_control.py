"""Losing a publication or leaking it to a different width must falsify its witness."""
import subprocess
import sys
for binary in sys.argv[1:]:
    for control, assertion in ((1, 'parser latches ordinary owner hint'),
                               (2, 'an unobserved width stays late')):
        result = subprocess.run([binary, str(control)], capture_output=True, text=True, timeout=15)
        assert result.returncode == 1 and assertion in result.stderr, (binary, control, result)
        print(f'PASS held rank control {binary} {control}: {assertion}')
