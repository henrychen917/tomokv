"""Run one E3 correctness suite with the repository's managed loopback fixture.

The single-shard expireindex timing legs belong to the release panel.
For HEXPIRE the restart checks can run independently of DEBUG RELOAD.
"""
import argparse
from contextlib import closing
from pathlib import Path
import subprocess
import sys
from unittest.mock import patch

from compat2_support import Client, arguments, server


def restart(args, flags, command):
    data = (args.output / "data").resolve()
    data.mkdir(parents=True, exist_ok=False)
    flags += ["--dir", str(data)]
    if args.suite == "aof":
        flags += ["--appendonly", "yes", "--appendfsync", "always"]

    def boot(phase):
        return server(args.binary, args.output / phase, args.port, args.cores, args.mode,
                      args.engine, extra=flags)

    with boot("seed"):
        result = subprocess.check_output([*command, "persistbuild"], text=True)
        print(result, end="", flush=True)
        deadline, = [s.split("=")[1] for s in result.splitlines()
                     if s.startswith("PERSIST_DEADLINE=")]
        assert int(deadline) > 0
        if args.suite == "snapshot":
            with Client(args.port) as client:
                response = client.cmd("SAVE")
                assert response == b"OK", response
    with boot("restore"):
        subprocess.run([*command, f"persistcheck:{deadline}"], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    arguments(parser)
    parser.add_argument("suite", choices=("hexpire", "expireindex", "snapshot", "aof"))
    parser.add_argument("--databases", type=int, choices=(1, 16), default=1)
    parser.add_argument("--read-local", type=int, choices=(0, 1), default=0)
    parser.add_argument("--atomic", type=int, choices=(0, 1), default=1)
    args = parser.parse_args()
    index = args.suite == "expireindex"
    flags = ["--databases", str(args.databases), "--read-local", str(args.read_local),
             "--atomic", str(args.atomic)]
    if index:
        flags += ["--shards", "1"]
    elif args.databases == 1:
        # Match the feature battery's default load balancing.
        flags += ["--key-lb", "1", "--client-lb", "1"]
    endpoint = ["127.0.0.1", str(args.port)]
    command = [sys.executable, "-B", str(Path(__file__).with_name("hexpire.py")), *endpoint]
    if args.suite in ("snapshot", "aof"):
        return restart(args, flags, command)
    with server(args.binary, args.output, args.port, args.cores, args.mode, args.engine,
                extra=flags):
        if not index:
            subprocess.run(command, check=True)
            return
        with patch.object(sys, "argv", ["expireindex.py", *endpoint]):
            import expireindex as battery
        client = battery.C()
        with closing(client.s), closing(client.f):
            assert client.shard_count() == 1
            battery.leg_semantics(client)
            battery.leg_active_expiry_survives_migration(client)
            if battery.FAIL:
                raise SystemExit(f"{battery.FAIL} expireindex failures")
            print("PASS expireindex semantics and active expiry")


if __name__ == "__main__":
    main()
