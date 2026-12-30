#!/usr/bin/env python3
"""Run only small serverless units; caller holds lk-build's lock."""
import subprocess
import sys

if len(sys.argv) > 2:
    binary, case, message = sys.argv[1:]
    result = subprocess.run([binary, case], capture_output=True, text=True)
    assert result.returncode == 1 and message in result.stderr, result
    print('PASS negative control:', case, result.stderr.strip())
else:
    for case in ('alert', 'reset', 'limit', 'kill', 'idle', 'query', 'empty'):
        subprocess.run([sys.argv[1], case], check=True)
