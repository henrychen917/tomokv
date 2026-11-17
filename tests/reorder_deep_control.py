"""Compile-time policy removals must fail the corresponding fake-clock witness."""
import subprocess
for image in ('unit', 'db0-unit'):
    for variant, assertion in (
        ('ignore-time', 'deep time ramp bounds multiplier'),
        ('reset-dip', 'deep short dip retains level'),
        ('no-decay', 'deep shallow T decays one level'),
    ):
        binary = f'build/reorder-deep-{variant}-{image}'
        result = subprocess.run([binary], capture_output=True, text=True, timeout=15)
        assert result.returncode == 1 and assertion in result.stderr, (binary, result)
        print(f'PASS held deep deletion {binary}: {assertion}', flush=True)
