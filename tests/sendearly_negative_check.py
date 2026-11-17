#!/usr/bin/env python3
"""Require clause-deletion controls to reject early-service order in both images."""
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]
for name in ('sendearly-negative-unit', 'sendearly-db0-negative-unit'):
    result = subprocess.run([str(root / 'build' / name)], capture_output=True, text=True, timeout=5)
    marker = 'FAIL sendearly: prepared entry must precede first long unit before service'
    if result.returncode != 1 or marker not in result.stderr:
        raise SystemExit(f'FAIL {name}: exit={result.returncode}\n{result.stdout}{result.stderr}')
    print(f'PASS {name}: clause deletion rejected at first long unit')

for name in ('sendearly-rev1-unit', 'sendearly-db0-rev1-unit'):
    result = subprocess.run([str(root / 'build' / name)], capture_output=True, text=True, timeout=5)
    marker = 'FAIL sendearly: equal send cost must preserve guaranteed service'
    if result.returncode != 1 or marker not in result.stderr:
        raise SystemExit(f'FAIL {name}: exit={result.returncode}\n{result.stdout}{result.stderr}')
    print(f'PASS {name}: revision 1 rejected at guaranteed-service equality')
