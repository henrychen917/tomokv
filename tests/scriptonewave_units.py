#!/usr/bin/env python3
"""Bounded production owner schedules and mutation controls; run under lk-build."""
import resource
import subprocess

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
controls = {
    1: 'zero arrival parks',
    2: 'Crossing causes exactly one blind restart',
    3: 'Completing group is not read before decision',
    4: 'wounded attempt never runs Lua',
    5: 'script guard publishes cancellation before completion',
    6: 'plain writer cannot pass first read',
    9: 'bounded script completion and released pending credit',
    10: 'optimistic undecided record cancelled by scatter writer',
    11: 'claim APPLY contributes no scatter cancel targets',
}
for binary in ('scriptonewave-unit', 'scriptonewave-db0-unit'):
    for mode in ('1s', '2s'):
        for atomic in ('0', '1'):
            for control in (0, *controls):
                selected = binary.replace("scriptonewave-", "scriptonewave-barrier-") if control == 1 else binary
                result = subprocess.run([f'./build/{selected}', mode, atomic, str(control)],
                                        capture_output=True, text=True, timeout=20)
                if control:
                    if result.returncode == 0 or controls[control] not in result.stderr:
                        raise SystemExit(f'FAIL {binary} {mode} {atomic} control={control}:\n'
                                         f'{result.stdout}{result.stderr}')
                elif result.returncode:
                    raise SystemExit(f'FAIL {binary} {mode} {atomic}:\n{result.stdout}{result.stderr}')
            print(f'PASS {binary} {mode} atomic={atomic}: normal and {len(controls)} failing controls')
