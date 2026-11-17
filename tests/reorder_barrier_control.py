"""Compiled barrier deletions must fail the designated order assertion."""
import subprocess
import sys
for binary in sys.argv[1:]:
    assertion = ('special admits its own read before write' if binary.endswith('no-connection')
                 else 'control must empty held queue')
    result = subprocess.run([binary], capture_output=True, text=True, timeout=15)
    assert result.returncode == 1 and assertion in result.stderr, (binary, result)
    print(f'PASS compiled barrier deletion {binary}: {assertion}', flush=True)
