#!/usr/bin/env python3
"""Caller holds lk-build; serverless bounded schedules only."""
import subprocess
for image in ("", "-db0"):
    binary = "./build/execonewave" + image + "-unit"
    for mode in ("1s", "2s"):
        for atomic in ("0", "1"):
            subprocess.run([binary, mode, atomic], check=True, timeout=20)
            # onewave11 candidate (a): both modes run the arrival protocol; removing its
            # arrival block (control 5) must fail in each. The fused one-wave controls 1-4
            # exercise code compiled only with TOMO_EXECONEWAVE_FUSED_ONEWAVE.
            controls = ((5, "split first invocation waits for arrival"),)
            for control, reason in controls:
                control_binary = "./build/execonewave-control" + image + "-unit" if control == 1 else binary
                result = subprocess.run([control_binary, mode, atomic, str(control)], capture_output=True,
                                        text=True, timeout=20)
                assert result.returncode == 1 and reason in result.stderr, (binary, mode, atomic, control, result.stderr)
                print(f"PASS negative {binary} {mode} atomic={atomic} control={control}: {reason}", flush=True)
