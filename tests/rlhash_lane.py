#!/usr/bin/env python3
"""Bounded lane validation runner. Owns every child PID and stops it in finally.
This is correctness-only: no benchmark, gate invocation, or rate assertion.
"""
import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import _lib

ROOT = Path(__file__).resolve().parents[1]


@contextlib.contextmanager
def boot(binary, port, cores, output, *, engine="epoll", atomic=1, reorder=0,
         read_local=1, mode="1s", tsan=False, tsan_suppressions=None, extra=()):
    output.mkdir(parents=True, exist_ok=True)
    logfile = output / "server.log"
    command = ["taskset", "-c", cores]
    if tsan: command += ["setarch", "x86_64", "-R"]
    command += [str(Path(binary).resolve()), "--port", str(port), "--thread-mode", mode,
                "--net-io", engine, "--shards", "16", "--read-local", str(read_local),
                "--atomic", str(atomic), "--reorder", str(reorder), "--key-lb", "0", "--client-lb", "0",
                "--flip-auto", "0", "--enable-debug-command", "yes", "--save", ""]
    if mode == "2s": command += ["--ratio", "6:2"]
    command += list(extra)
    from splitroute import route
    routed = route(command)
    binary = routed[command.index(str(Path(binary).resolve()))]
    command = routed
    env = {**os.environ, "LC_ALL": "C", "ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
           "UBSAN_OPTIONS": "halt_on_error=1", "TSAN_OPTIONS": "halt_on_error=1:exitcode=66"}
    if tsan_suppressions:
        env["TSAN_OPTIONS"] += ":suppressions=" + str(Path(tsan_suppressions).resolve())
    with Path(binary).open("rb") as image:
        binary_sha256 = hashlib.file_digest(image, "sha256").hexdigest()
    with logfile.open("w") as log:
        proc = subprocess.Popen(command, cwd=output, env=env, stdout=log, stderr=subprocess.STDOUT)
        (output / "boot.json").write_text(json.dumps({"argv": command, "pid": proc.pid, "binary_sha256": binary_sha256, "LC_ALL": "C", "TSAN_OPTIONS": env["TSAN_OPTIONS"]}, indent=2))
        try:
            ready = _lib.wait_ready("127.0.0.1", port, process=proc, log_path=logfile, timeout=30)
            ready.close()
            yield proc
            assert proc.poll() is None, "server exited during battery: " + logfile.read_text()[-5000:]
        finally:
            if proc.poll() is None: proc.terminate()
            try: proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                proc.kill(); proc.wait()
            (output / "exit.json").write_text(json.dumps({"pid": proc.pid, "returncode": proc.returncode}))
    if proc.returncode != 0:
        raise AssertionError("server failed/shutdown failed: " + logfile.read_text()[-8000:])


def run(output, label, script, args, cores, timeout=180):
    command = ["taskset", "-c", cores, sys.executable, str(ROOT / "tests" / script), *map(str, args)]
    start = time.monotonic()
    with (output / (label + ".log")).open("w") as log:
        result = subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, timeout=timeout)
    receipt = {"label": label, "argv": command, "returncode": result.returncode,
               "seconds": round(time.monotonic() - start, 3)}
    (output / (label + ".json")).write_text(json.dumps(receipt, indent=2))
    print(json.dumps(receipt), flush=True)
    assert result.returncode == 0, (output / (label + ".log")).read_text()[-6000:]


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--binary", required=True)
    p.add_argument("--reference-binary")
    p.add_argument("--output", required=True)
    p.add_argument("--cores", default="0-7")
    p.add_argument("--client-cores", default="8-15")
    p.add_argument("--port", type=int, default=21000)
    p.add_argument("--tsan", action="store_true")
    p.add_argument("--tsan-suppressions", help="Explicit diagnostic-race suppression; recorded in boot.json")
    p.add_argument("--engine", choices=("epoll", "uring", "all"), default="all")
    p.add_argument("--atomic", type=int, choices=(0, 1))
    p.add_argument("--reorder", type=int, choices=(0, 1))
    p.add_argument("--seconds", type=float, default=2)
    p.add_argument("--g1-only", action="store_true")
    p.add_argument("--databases", type=int, help="Exercise the single-database compiled namespace")
    a = p.parse_args(argv)
    out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    reference = out / "reference-wire.json"
    extra = ["--databases", str(a.databases)] if a.databases is not None else []
    with boot(a.reference_binary or a.binary, a.port, a.cores, out / "reference",
              read_local=0, tsan=a.tsan and not a.reference_binary, extra=extra):
        run(out, "reference", "read_local_hash.py", ["127.0.0.1", a.port, "--transcript", reference,
                                                        "--transcript-only"], a.client_cores)
    for engine in (("epoll", "uring") if a.engine == "all" else (a.engine,)):
        for atomic in ((0, 1) if a.atomic is None else (a.atomic,)):
            for reorder in ((0, 1) if a.reorder is None else (a.reorder,)):
                label = "%s-at%d-ro%d" % (engine, atomic, reorder)
                cell = out / label; cell.mkdir(exist_ok=True)
                with boot(a.binary, a.port, a.cores, cell, engine=engine, atomic=atomic,
                          reorder=reorder, tsan=a.tsan, tsan_suppressions=a.tsan_suppressions, extra=extra):
                    run(cell, "G1", "read_local_hash.py", ["127.0.0.1", a.port, "--reference", reference], a.client_cores)
                    if not a.g1_only:
                        run(cell, "G2-P3", "rlorder_probe.py", ["--hash", "--port", a.port, "--seconds", a.seconds], a.client_cores)
                        run(cell, "G3-P2", "tornread.py", ["--hash", "--port", a.port, "--seconds", a.seconds], a.client_cores)
                        run(cell, "P1", "hash_ryow.py", ["--port", a.port], a.client_cores)
                        run(cell, "P4", "hash_aba.py", ["--port", a.port, "--seconds", a.seconds], a.client_cores)
    return 0


if __name__ == "__main__": raise SystemExit(main())
