#!/usr/bin/env python3
"""Expand requested aggregate unit goals to their executable outputs, never link inputs."""
import os
from pathlib import Path
import sys

rules = {}
for line in sys.stdin:
    if line.startswith((' ', '\t', '#')) or ': ' not in line:
        continue
    target, deps = line.rstrip().split(': ', 1)
    if target.startswith('build/') and '=' not in target:
        rules[target] = deps.split()
seen = set()
def outputs(target):
    if target in seen or not target.startswith('build/') or '..' in Path(target).parts:
        return
    seen.add(target)
    path = Path(target)
    if path.is_file() and os.access(path, os.X_OK):
        # An executable goal is a boundary: its link prerequisites are never outputs.
        if path.name not in ('tomokv', 'tomokv-split'):
            print(target)
        return
    for dependency in rules.get(target, []):
        outputs(dependency)
for goal in sys.argv[1:]:
    outputs(goal)
