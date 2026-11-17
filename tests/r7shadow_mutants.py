#!/usr/bin/env python3
"""Held-rank controls replace the five retired shadow/pick-quota mutants.
Build the two rank fixtures first; invoke this serverless checker through lk-build.
"""
import os
from pathlib import Path
import subprocess
ROOT = Path(__file__).resolve().parents[1]
assert set(os.sched_getaffinity(0)) <= set(range(112, 128)), 'pin this unit builder to CPUs 112-127'
subprocess.run(['python3', 'tests/held_rank_control.py',
                'build/r7shadow-unit', 'build/r7shadow-db0-unit'], cwd=ROOT, check=True)
