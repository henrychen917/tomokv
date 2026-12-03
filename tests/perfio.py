#!/usr/bin/env python3
"""IO4.19 / PFDATATY.1 regressions, adapted from audit T16/T16b and shape T5/T13.

Owns its boot and port. Gate callers must stop their pre-booted candidate first.
Each arming condition is mandatory; no absent migration or timing window is skipped.
"""
import argparse
from collections import Counter, defaultdict
from contextlib import contextmanager, ExitStack, closing
import json
import os
from pathlib import Path
import re
import socket
import statistics
import subprocess
import time

from _lib import Conn, RespError, encode, info, wait_ready

FIXTURE = Path(__file__).parent / "fixtures/perfio-stream.json"


def emit(**row):
    print(json.dumps(row, sort_keys=True), flush=True)


@contextmanager
def boot(args, label, extra=()):
    directory = args.output.resolve() / label
    directory.mkdir(parents=True, exist_ok=True)
    with socket.socket() as probe:
        assert probe.connect_ex(("127.0.0.1", args.port)) != 0, "owned port already busy"
    argv = ["taskset", "-c", args.cores, str(args.binary.resolve()),
            "--bind", "127.0.0.1", "--port", str(args.port), "--dir", str(directory),
            "--save", "", "--appendonly", "no", "--enable-debug-command", "yes"]
    if not args.oracle:
        argv += ["--databases", "1", "--thread-mode", args.mode, "--shards", "16",
                 "--net-io", args.net_io, "--flip-auto", "0", "--key-lb", "0",
                 "--client-lb", "0", "--enable-debug-command", "yes", *extra]
        if args.mode == "1s":
            argv += ["--read-local", str(getattr(args, "read_local", 1))]
        else:
            argv += ["--ratio", args.ratio]
    emit(event="boot", argv=argv, affinity=sorted(os.sched_getaffinity(0)))
    with (directory / "server.log").open("w") as log:
        p = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
        c = None
        try:
            c = wait_ready("127.0.0.1", args.port, timeout=15, process=p,
                           log_path=None if args.oracle else directory / "server.log")
            yield c, p
        finally:
            if c:
                c.close()
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait(timeout=5)
            emit(event="stop", pid=p.pid, rc=p.returncode)
    assert p.returncode == 0, (p.returncode, (directory / "server.log").read_text()[-2000:])
    # An io_uring-held listener reference can retire just after process exit.
    # Wait only after reaping our child; never replace or stop a foreign listener.
    deadline = time.monotonic() + 2
    while True:
        with socket.socket() as probe:
            if probe.connect_ex(("127.0.0.1", args.port)) != 0:
                break
        assert time.monotonic() < deadline, "owned listener did not retire after child exit"
        time.sleep(.01)


def epoll_snapshot(pid):
    fds = {}
    for p in Path(f"/proc/{pid}/fd").iterdir():
        try:
            fds[int(p.name)] = os.readlink(p)
        except FileNotFoundError:
            pass
    sockets = {fd: int(re.fullmatch(r"socket:\[(\d+)\]", target)[1])
               for fd, target in fds.items() if target.startswith("socket:[")}
    registered = defaultdict(list)
    stale = []
    for ep, target in fds.items():
        if target != "anon_inode:[eventpoll]":
            continue
        for line in Path(f"/proc/{pid}/fdinfo/{ep}").read_text().splitlines():
            m = re.search(r"tfd:\s+(\d+).*data:\s*([0-9a-f]+).*ino:\s*([0-9a-f]+)", line)
            if not m or int(m[2], 16) >> 56 != 2:  # UrKind::Recv, excluding listeners
                continue
            fd, inode = int(m[1]), int(m[3], 16)
            # The inode, not just fd existence, detects reuse by a different socket.
            registered[inode].append(ep)
            if sockets.get(fd) != inode:
                stale.append([ep, fd, inode])
    duplicates = {str(k): v for k, v in registered.items() if len(v) > 1}
    return dict(stale=stale, duplicates=duplicates,
                registrations=sum(map(len, registered.values()))), registered


def audit(pid, phase, expected):
    row, registered = epoll_snapshot(pid)
    emit(event="epoll", phase=phase, stale=len(row["stale"]),
         duplicates=len(row["duplicates"]), registrations=row["registrations"])
    assert not row["stale"] and not row["duplicates"], (phase, row)
    assert row["registrations"] == expected, (phase, row, expected)
    return registered


def wait_epoll_move(pid, inode, destination_ep, deadline):
    # Observe this socket without waking it: unrelated client-LB moves cannot
    # complete this wait, and duplicate registrations cannot satisfy it either.
    while True:
        _, registered = epoll_snapshot(pid)
        if registered.get(inode) == [destination_ep]:
            return
        assert time.monotonic() < deadline, (
            "selected client-LB move never completed within 35 seconds",
            inode, destination_ep, registered.get(inode))
        time.sleep(.001)


def traffic(peers, rounds=40, batch=1):
    request = encode("PING") * batch
    for _ in range(rounds):
        for c in peers:
            c.raw(request)
        for c in peers:
            for _ in range(batch):
                assert c.read() == b"PONG"


def events(admin, peers, phase):
    traffic(peers, 4)
    before = info(admin, "stats")
    traffic(peers)
    after = info(admin, "stats")
    e = int(after["net_io_epoll_events"]) - int(before["net_io_epoll_events"])
    n = int(after["total_commands_processed"]) - int(before["total_commands_processed"])
    assert n == 40*len(peers)+1, (phase, "unexpected command count", n)
    emit(event="events", phase=phase, events=e, commands=n, per_command=e/n)
    assert e == n, f"{phase}: expected 1.000 epoll event/command, got {e}/{n}"


def epoll_flip(args):
    # The exact one-event-per-command oracle predates policy 2's intentional
    # slow-owner wake events. Pin that policy and placement input explicitly.
    with boot(args, "epoll-flip", ["--wb-policy", "1", "--net-incoming-cpu", "0"]) as (admin, p), ExitStack() as stack:
        peers = [stack.enter_context(closing(Conn("127.0.0.1", args.port))) for _ in range(200)]
        traffic(peers, 1)
        shape = dict(zip(*[iter(admin.must("FLIP"))]*2))
        total = shape[b"live_io"] + shape[b"live_ex"]
        audit(p.pid, "initial", len(peers)+1)
        events(admin, peers[:64], "initial")
        failures = []
        for i, nio in enumerate([total//4, total//2, total*3//4, total//2]*3):
            reply = admin.cmd("FLIP", nio, total-nio)
            if reply != b"OK":
                failures.append(f"FLIP {i}: {reply}")
                break
            traffic(peers, 2)
            # Retain both T16's growth and T16b's event amplification on a broken arm.
            # Every failed assertion is retained and fails the row after collection.
            for check in (lambda: audit(p.pid, f"flip-{i}", len(peers)+1),
                          lambda: events(admin, peers[:64], f"flip-{i}")):
                try: check()
                except AssertionError as error: failures.append(str(error))
        assert not failures, failures


def epoll_lb(args):
    # Policy admission and a three-source-pass destination ACK are allowed to
    # refuse a move. They are not an arming mechanism for a transport regression.
    # DEBUG CLIENT-LB requests the normal source transfer from a destination whose
    # own IO has already reserved capacity; readiness/lifetime fences still apply.
    with boot(args, "epoll-lb", ["--client-lb", "1", "--wb-policy", "1", "--net-incoming-cpu", "0"]) as (admin, p), ExitStack() as stack:
        peers = [stack.enter_context(closing(Conn("127.0.0.1", args.port))) for _ in range(96)]
        traffic(peers, 1)
        registered = audit(p.pid, "lb-initial", len(peers)+1)
        events(admin, peers, "lb-initial")
        ports = {}
        for line in Path(f"/proc/{p.pid}/net/tcp").read_text().splitlines()[1:]:
            columns = line.split()
            if int(columns[1].split(":")[1], 16) == args.port:
                ports[int(columns[2].split(":")[1], 16)] = int(columns[9])
        owners = defaultdict(list)
        for c in peers:
            inode = ports[c.sock.getsockname()[1]]
            assert len(registered[inode]) == 1
            owners[registered[inode][0]].append(c)
        source_ep, source_peers = max(owners.items(), key=lambda item: len(item[1]))
        assert len(source_peers) >= 2 and len(owners) >= 2, "missing source/waker/destination owners"
        selected, waker = source_peers[:2]
        destination_ep, destination_peers = next((ep, group) for ep, group in owners.items()
                                                 if ep != source_ep)
        destination = destination_peers[0]
        destination_inode = ports[destination.sock.getsockname()[1]]
        client_id = selected.must("CLIENT", "ID")
        source_io = selected.must("DEBUG", "IO-THREAD")
        destination_io = destination.must("DEBUG", "IO-THREAD")
        assert source_io != destination_io, "same IO cannot arm a transfer"
        inode = ports[selected.sock.getsockname()[1]]
        before = int(info(admin, "LB")["tomokv_clientlb_moves"])
        deadline = time.monotonic() + 35
        attempts = 0
        while True:
            attempts += 1
            # The destination can itself migrate while owner observation is
            # still arming. Pipeline its IO witness with the directed request:
            # the same connection cannot migrate between these commands while
            # its protocol/ROB is busy. Do not reuse its pre-retry owner.
            destination.raw(encode("DEBUG", "CLIENT-LB", client_id) +
                            encode("DEBUG", "IO-THREAD"))
            reply = destination.read()
            requested_io = destination.read()
            if reply == b"OK":
                destination_io = requested_io
                _, armed = epoll_snapshot(p.pid)
                assert len(armed.get(destination_inode, [])) == 1, (
                    "destination socket is not uniquely registered", destination_inode,
                    armed.get(destination_inode))
                destination_ep = armed[destination_inode][0]
                break
            assert isinstance(reply, RespError) and str(reply) == "ERR DEBUG CLIENT-LB client has no owner observation", reply
            assert time.monotonic() < deadline, "client-LB owner observation never armed within 35 seconds"
            time.sleep(.01)
        # Wake the source through a DIFFERENT client, leaving the selected client
        # idle until its own inode is registered on the destination epoll.
        assert waker.must("PING") == b"PONG"
        emit(event="lb-armed", client_id=client_id, inode=inode, attempts=attempts,
             source_io=source_io, destination_io=destination_io,
             source_ep=source_ep, destination_ep=destination_ep)
        try:
            wait_epoll_move(p.pid, inode, destination_ep, deadline)
        except AssertionError:
            emit(event="lb-timeout", client_id=client_id,
                 actual_io=selected.must("DEBUG", "IO-THREAD"),
                 destination_io=destination.must("DEBUG", "IO-THREAD"),
                 lb=info(admin, "LB"))
            raise
        after = int(info(admin, "LB")["tomokv_clientlb_moves"])
        emit(event="lb-witness", trigger="DEBUG CLIENT-LB", attempts=attempts,
             client_id=client_id, source_io=source_io, destination_io=destination_io,
             before=before, after=after)
        # Other clients may move too; the selected socket above is the witness.
        assert after >= before + 1, "directed client-LB move was not counted"
        traffic(peers, 2)  # replies prove destination installation, without a guessed sleep
        moved = audit(p.pid, "lb-moved", len(peers)+1)
        current_io = selected.must("DEBUG", "IO-THREAD")
        emit(event="lb-destination", client_id=client_id, inode=inode,
             source_ep=source_ep, destination_ep=destination_ep,
             actual_ep=moved.get(inode), source_io=source_io,
             destination_io=destination_io, actual_io=current_io)
        assert moved[inode] == [destination_ep], ("selected socket did not move", inode, moved[inode])
        assert current_io == destination_io
        events(admin, peers, "lb-moved")


def populate(c, n, key="x"):
    for start in range(0, n, 256):
        count = min(256, n-start)
        c.raw(b"".join(encode("XADD", key, f"{i+1}-0", "f", "v")
                        for i in range(start, start+count)))
        for i in range(start, start+count):
            assert c.read() == f"{i+1}-0".encode()


def stream_latency(c):
    samples = {}
    for n in (1000, 100000):
        c.must("DEL", "x", "plain")
        populate(c, n)
        c.must("SET", "plain", "ok")
        c.must("XGROUP", "CREATE", "x", "g", "0")
        for label, first in [("xlen", encode("XLEN", "x")),
                             ("xreadgroup", encode("XREADGROUP", "GROUP", "g", "c",
                                                  "COUNT", 1, "STREAMS", "x", ">"))]:
            times = []
            for _ in range(33):
                start = time.perf_counter_ns()
                c.raw(first + encode("GET", "plain"))
                one, two = c.read(), c.read()
                times.append(time.perf_counter_ns()-start)
                assert two == b"ok"
                assert one == n if label == "xlen" else len(one[0][1]) == 1
            samples[n, label] = times
            emit(event="latency", entries=n, prefix=label, samples_ns=times,
                 median_ns=statistics.median(times), p99_ns=sorted(times)[-1])
    # Fixed bounds on the 33 paired GET-after-XREADGROUP samples at 100k entries (maintainer
    # decision, wave2): the median stays below 3 ms and every sample below the audited 12 ms
    # stall. PRE (O(stream) delivery) has a 22.9 ms median and fails both; one scheduler hiccup
    # on a shared box no longer fails a POST row. No baseline-dependent tolerance that could let
    # two equally slow arms pass. Retain all raw samples; report every failed bound.
    worst = samples[100000, "xreadgroup"]
    median, peak = statistics.median(worst), max(worst)
    emit(event="latency-bounds", entries=100000, prefix="xreadgroup", median_ns=median,
         max_ns=peak, median_bound_ns=3_000_000, max_bound_ns=12_000_000)
    failed = []
    if median >= 3_000_000:
        failed.append(f"median GET after XREADGROUP {median / 1e6:.3f} ms is not below 3 ms")
    if peak >= 12_000_000:
        failed.append(f"slowest GET after XREADGROUP {peak / 1e6:.3f} ms is not below 12 ms")
    assert not failed, "; ".join(failed)


def metadata(c):
    records = []
    def snapshot(label):
        g = dict(zip(*[iter(c.must("XINFO", "GROUPS", "x")[0])]*2))
        full = dict(zip(*[iter(c.must("XINFO", "STREAM", "x", "FULL", "COUNT", 1))]*2))
        f = dict(zip(*[iter(full[b"groups"][0])]*2))
        fields = (b"last-delivered-id", b"entries-read", b"lag")
        project = lambda v: [v[x].decode() if isinstance(v[x], bytes) else v[x] for x in fields]
        assert project(g) == project(f), (label, g, f)
        records.append([label, project(g)])
    def read(count=1):
        return c.must("XREADGROUP", "GROUP", "g", "c", "COUNT", count, "STREAMS", "x", ">")
    cases = ("plain", "xdel-ahead", "xdel-cursor", "xtrim", "xsetid", "xclaim",
             "xautoclaim", "entriesread", "arbitrary", "tail", "reload", "trim-empty", "entriesread-max", "entriesread-nearmax",
             "entriesadded-wrap", "entriesadded-tail")
    for case in cases:
        c.must("DEL", "x")
        populate(c, 8)
        cursor = "4-0" if case == "arbitrary" else "$" if case == "tail" else "0"
        suffix = ["ENTRIESREAD", 40] if case == "entriesread" else []
        c.must("XGROUP", "CREATE", "x", "g", cursor, *suffix)
        snapshot(case+":created")
        read(2)
        snapshot(case+":delivered")
        if case == "xdel-ahead": c.must("XDEL", "x", "5-0")
        elif case == "xdel-cursor": c.must("XDEL", "x", "2-0")
        elif case == "xtrim": c.must("XTRIM", "x", "MAXLEN", 4)
        elif case == "xsetid": c.must("XSETID", "x", "9-0", "ENTRIESADDED", 20, "MAXDELETEDID", "4-0")
        elif case == "xclaim": c.must("XCLAIM", "x", "g", "other", 0, "1-0", "LASTID", "4-0")
        elif case == "xautoclaim":
            c.must("XDEL", "x", "1-0")
            c.must("XAUTOCLAIM", "x", "g", "other", 0, "0-0", "COUNT", 2)
        elif case in ("entriesread", "entriesread-max", "entriesread-nearmax"):
            value = {"entriesread": 40, "entriesread-max": 2**63-1, "entriesread-nearmax": 2**63-2}[case]
            c.must("XGROUP", "SETID", "x", "g", "2-0", "ENTRIESREAD", value)
        elif case in ("entriesadded-wrap", "entriesadded-tail"):
            c.must("XSETID", "x", "8-0", "ENTRIESADDED", 2**63-1)
            c.must("XADD", "x", "9-0", "f", "v")
            c.must("XADD", "x", "10-0", "f", "v")
            if case == "entriesadded-tail": c.must("XGROUP", "SETID", "x", "g", "8-0")
        elif case == "tail": c.must("XADD", "x", "9-0", "f", "v")
        elif case == "reload": c.must("DEBUG", "RELOAD")
        elif case == "trim-empty": c.must("XTRIM", "x", "MAXLEN", 0)
        snapshot(case+":changed")
        for i in range(7):
            read()
            snapshot(case+f":next-{i}")
    return records


def main():
    started = time.monotonic()
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("case", choices=["epoll-flip", "epoll-lb", "stream", "metadata"])
    ap.add_argument("--binary", type=Path, required=True)
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--cores", required=True)
    ap.add_argument("--ratio", default="6:2")
    ap.add_argument("--mode", choices=["1s", "2s"], default="2s")
    ap.add_argument("--net-io", default="epoll")
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--oracle", action="store_true")
    ap.add_argument("--record-oracle", action="store_true")
    args = ap.parse_args()
    if args.case == "epoll-flip": epoll_flip(args)
    elif args.case == "epoll-lb": epoll_lb(args)
    else:
        with boot(args, args.case) as (c, _):
            actual = metadata(c)
            (args.output / "metadata.json").write_text(json.dumps(actual, indent=2)+"\n")
            if args.record_oracle:
                assert args.oracle, "fixtures may only be recorded from the oracle"
                FIXTURE.write_text(json.dumps(actual, indent=2)+"\n")
            else:
                expected = json.loads(FIXTURE.read_text())
                differences = [(a, b) for a, b in zip(actual, expected) if a != b]
                emit(event="metadata", cases=len(actual), differences=differences)
                if args.case == "stream":
                    if os.environ.get("GATE_PROOF_NO_RATES") == "1":
                        assert os.environ.get("GATE_ONLY_JOBS"), "correctness-only stream proof requires a partial gate"
                        emit(event="NOT RUN", reason="stream latency benchmark belongs to the maintainer; partial correctness proof")
                    else:
                        stream_latency(c)
                assert actual == expected, "entries-read/lag differ from Redis 7.4 oracle"
    emit(result="PASS", case=args.case, elapsed_s=time.monotonic()-started)


if __name__ == "__main__":
    main()
