#!/usr/bin/env python3
"""Require directed assertions to reject each reverted fix (run under lk-build)."""
import resource
import signal
import subprocess

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
expected = {
    'xread': 'rob.dispatch_id() == start + 2 && rob.plain_hold().live()',
}
for arm in expected:
    result = subprocess.run([f'./build/s1a-controls/{arm}/unit', '--' + arm],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                            timeout=10)
    print(result.stdout, end='')
    assert result.returncode == -signal.SIGABRT, (arm, result.returncode)
    assert expected[arm] in result.stdout, (arm, 'wrong assertion', result.stdout)
    print(f'PASS {arm}: reverted fix rejected by assertion')
