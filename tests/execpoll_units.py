#!/usr/bin/env python3
"""Small deterministic correctness fixtures; caller holds the build/unit lock."""
import subprocess

for binary in ("./build/execpoll-unit", "./build/execpoll-db0-unit"):
    print("IMAGE " + binary, flush=True)
    for mode in ("1s", "2s"):
        for shape in ("same", "distributed"):
            for count, kind in ((2, "GETSET"), (8, "GETSET"), (32, "GETSET"), (8, "SET")):
                subprocess.run([binary, mode, shape, str(count), kind, "4"], check=True)
        subprocess.run([binary, mode, "distributed", "8", "GETSET", "4", "off"], check=True)
        subprocess.run([binary, mode, "distributed", "8", "GETSET", "4", "late"], check=True)
        subprocess.run([binary, mode, "distributed", "8", "GETSET", "4", "on", "0"], check=True)
    subprocess.run([binary, "1s", "distributed", "8", "GETSET", "8"], check=True)

    for mode in ("1s", "2s"):
        for atomic in ("0", "1"):
            subprocess.run([binary, mode, "distributed", "8", "GETSET", "4", "late", atomic], check=True)
        for scenario in ("error", "close", "abort", "wound"):
            subprocess.run([binary, mode, "distributed", "8", "GETSET", "4", "on", "1", scenario], check=True)

for image in ("", "-db0"):
    for mode in ("1s", "2s"):
        for control, reason in (("noguard", "guard prevents unchanged barrier executions"),
                                ("nosignal", "bounded EXEC liveness"),
                                ("backstop", "conflict-free has no backstop resumptions")):
            binary = "./build/execwait-" + control + image + "-unit"
            result = subprocess.run([binary, mode, "distributed", "8", "GETSET", "4", "late", "1", "wait"],
                                    capture_output=True, text=True, timeout=10)
            assert result.returncode == 1 and reason in result.stderr, (binary, result.returncode, result.stderr)
            print("PASS negative " + binary + " " + mode + ": " + reason, flush=True)

        binary = "./build/execpoll-negative" + image + "-unit"
        result = subprocess.run([binary, mode, "distributed", "8", "GETSET", "4", "late"],
                                capture_output=True, text=True, timeout=10)
        reason = "late remote placement records exactly one no-progress re-execution"
        assert result.returncode == 1 and reason in result.stderr, (binary, result.returncode, result.stderr)
        print("PASS negative " + binary + " " + mode + ": " + reason, flush=True)
