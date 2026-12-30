"""Functional CONFIG and reply checks. Each boot uses a private directory.

`zc-min -1` is measured at boot, over the sizes at which a loan can pay, and found (audit BAL.6: only
values up to 3 KB were tried, and each gap between two of them counted as a loss, so that loans were
always switched off). A running server refuses it: it answered nobody for seconds while it measured
(audit NET.10)."""
import argparse
from contextlib import closing
from pathlib import Path
import subprocess
import sys
import threading
import time

from _gate_process import server, info
from _lib import Conn, RespError, encode, wait_until


def configuration(c, expected):
    assert c.must("CONFIG", "GET", "zc-min") == [b"zc-min", str(expected).encode()]
    fields = info(c, "SERVER")
    assert int(fields["zc_min"]) == expected
    if expected >= 0:
        assert int(fields["zc_effective"]) == expected
    else:
        assert fields["zc_status"] in ("supported", "no-win", "uncovered-tail")
        assert int(fields["zc_trials"]) and int(fields["zc_peak"])
        print("PASS measured at boot: loans from", fields["zc_effective"], "bytes, tried up to",
              fields["zc_tested"], "in", int(fields["zc_probe_ns"]) // 10**6, "ms", flush=True)
        # Beyond what fits a socket buffer by itself, no copy is cheaper than two pointers.
        assert int(fields["zc_tested"]) > 65536 and int(fields["zc_effective"]) > 0
        assert (int(fields["zc_effective"]) > 0) == (fields["zc_status"] == "supported")
    assert fields["zc_draining"] == '0'
    return int(fields["zc_generation"])


def distinct_key(c, original):
    home = c.must("DEBUG", "SHARD", original)
    for i in range(256):
        other = f"other-{i}"
        if c.must("DEBUG", "SHARD", other) != home:
            return other
    raise AssertionError("no cross-shard pair")


def suppressed(c, other):
    # Observe the same two-owner gather both with and without a wire reply.
    # Each duplicate is a separate loan even when it names the same value.
    keys = ["large", other] * 2
    value = b"s" * 1536
    for key in keys[:2]:
        assert c.must("SET", key, value) == b"OK"

    def counters():
        fields = info(c, "STATS")
        return int(fields["zc_sends"]), int(fields["zc_releases"])

    assert wait_until(lambda: c.must("DEBUG", "BORROWCOUNT") == 0, 5)
    sends, released = counters()
    assert c.must("MGET", *keys) == [value] * len(keys)
    assert wait_until(lambda: c.must("DEBUG", "BORROWCOUNT") == 0, 5)
    sent, returned = counters()
    assert sent > sends and returned - released == len(keys), (sent - sends, returned - released)
    c.raw(encode("CLIENT", "REPLY", "SKIP") + encode("MGET", *keys) + encode("PING"))
    assert c.read() == b"PONG"
    assert wait_until(lambda: c.must("DEBUG", "BORROWCOUNT") == 0, 5)
    silent, total = counters()
    assert silent == sent and total - returned == len(keys), (silent - sent, total - returned)
    print("PASS suppressed MGET, no send, returned loans", total - returned, flush=True)


def refused(c, port, expected, generation):
    """Measuring now is refused at once, and nobody else waits meanwhile."""
    longest, over = [0.0], threading.Event()

    def neighbour():
        with closing(Conn("127.0.0.1", port)) as n:
            while not over.is_set():
                start = time.monotonic()
                assert n.must("PING") == b"PONG"
                longest[0] = max(longest[0], time.monotonic() - start)

    thread = threading.Thread(target=neighbour)
    thread.start()
    time.sleep(.05)
    results = [c.cmd("CONFIG", "SET", "zc-min", -1),
               c.cmd("CONFIG", "SET", "timeout", 17, "zc-min", -1)]
    over.set()
    thread.join()
    for result in results:
        assert isinstance(result, RespError) and "boot only" in str(result), result
    assert longest[0] < .5, ("a neighbour waited", longest[0])
    assert configuration(c, expected) == generation
    assert c.must("CONFIG", "GET", "timeout") == [b"timeout", b"0"]
    print("PASS refused on a running server, longest PING beside it", round(longest[0] * 1000, 1), "ms", flush=True)


def check(args, engine, dbs, strict, local, port):
    folder = args.output / f"{engine}-db{dbs}-strict{strict}-rl{local}"
    folder.mkdir(parents=True)
    config = folder / "server.conf"
    config.write_text("# local test\n")
    options = ["--shards", 16, "--net-io", engine, "--strict-order", strict, "--read-local", local]

    def boot(label, *more):
        return server(args.image, args.cpus, port, folder / label, options + list(more),
                      databases=dbs, config=config)

    with boot("initial", "--zc-min", -1) as (c, _):
        assert info(c, "SERVER")["net_io"] == engine
        generation = configuration(c, -1)
        # What the file keeps is the wish: the next boot measures again.
        assert c.must("CONFIG", "REWRITE") == b"OK"
        assert "zc-min -1" in config.read_text().splitlines()
        refused(c, port, -1, generation)
        for n in (0, 4294967295, 1536):
            assert c.must("CONFIG", "SET", "zc-min", n) == b"OK"
            generation += 1
            assert configuration(c, n) == generation
        for invalid in ("-2", "4294967296", b"1\x000"):
            result = c.cmd("CONFIG", "SET", "zc-min", invalid)
            assert isinstance(result, RespError), result
            assert configuration(c, 1536) == generation
        refused(c, port, 1536, generation)
        other = distinct_key(c, "large")
        if not local and not strict:
            suppressed(c, other)
        for n in (0, 1, 1024, 1280, 1535, 1536, 1537, 1792, 2048, 1 << 20):
            value = (bytes(range(256)) * ((n + 255) // 256))[:n]
            assert c.must("SET", "large", value) == b"OK"
            assert c.must("SET", other, value) == b"OK"
            c.raw(encode("GET", "large") + encode("MGET", "missing", "large", other) +
                  encode("PING"))
            assert [c.read(), c.read(), c.read()] == [value, [None, value, value], b"PONG"]
            if not local:
                before = int(info(c, "STATS")["zc_sends"])
                assert c.must("MGET", "large", other) == [value, value]
                sends = int(info(c, "STATS")["zc_sends"]) - before
                # Strict's optimistic gather copies at the read cut. Only
                # the ordinary owner gather can transfer loans to the IO.
                assert (sends > 0) == (not strict and n >= 1536), (strict, n, sends)
        assert c.must("MULTI") == b"OK"
        assert c.must("MGET", "large", other, "missing") == b"QUEUED"
        assert c.must("CONFIG", "SET", "zc-min", 0) == b"QUEUED"
        assert c.must("EXEC") == [[value, value, None], b"OK"]
        assert configuration(c, 0) == generation + 1
    with boot("restart") as (c, _):
        assert configuration(c, -1) == 1
        if not strict:
            # It puts back the value that it found, and a running server takes no -1.
            assert c.must("CONFIG", "SET", "zc-min", 2048) == b"OK"
            subprocess.run([sys.executable, "-B", str(Path(__file__).with_name("rlfix3_zc.py")),
                            "127.0.0.1", str(port)], check=True, timeout=60)
        if not local:
            assert c.must("CONFIG", "SET", "zc-min", 1) == b"OK"
            with closing(Conn("127.0.0.1", port, rcvbuf=131072)) as slow:
                value = b"z" * (1 << 20)
                assert c.must("SET", "slow", value) == b"OK"
                other = distinct_key(c, "slow")
                assert c.must("SET", other, value) == b"OK"
                if strict:
                    slow.raw(encode("GET", "slow") * 8)
                else:
                    slow.raw(encode("MGET", *(["slow", other] * 4)))
                assert wait_until(lambda: c.must("DEBUG", "BORROWCOUNT") > 0, 5)
                assert c.must("SET", "slow", b"replacement") == b"OK"
                # A reader that does not read holds nobody up: off answers while its loans are out.
                assert c.must("CONFIG", "SET", "zc-min", 0) == b"OK"
                assert c.must("DEBUG", "BORROWCOUNT") > 0
                with closing(Conn("127.0.0.1", port)) as peer:
                    assert info(peer, "SERVER")["zc_draining"] == "1"
                    assert peer.must("GET", "slow") == b"replacement"
                response = [slow.read() for _ in range(8)] if strict else slow.read()
                assert response == [value] * 8
                assert wait_until(lambda: c.must("DEBUG", "BORROWCOUNT") == 0, 5)
                # With nothing out, the same command gives the storage of the loans back.
                assert c.must("CONFIG", "SET", "zc-min", 0) == b"OK"
                assert info(c, "SERVER")["zc_draining"] == "0"
    print("PASS", folder.name, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("image")
    parser.add_argument("output", type=Path)
    parser.add_argument("--cpus", required=True)
    parser.add_argument("--port", type=int, required=True)
    args = parser.parse_args()
    for cell in (("epoll", 1, 0, 0), ("uring", 16, 0, 1), ("uring", 1, 1, 0), ("epoll", 16, 1, 0)):
        check(args, *cell, args.port)
    print("PASS zc-min on the wire", flush=True)
