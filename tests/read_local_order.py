#!/usr/bin/env python3
"""Read-local order acceptance: YCSB-shaped hash reads at pipeline depth 16.

This is a correctness/engagement battery, not a throughput benchmark. Each reader
checks command integrity and monotonic generations separately for every key.
"""
import argparse
import bisect
import json
import multiprocessing as mp
import queue
import random
import time

from rlorder_probe import Conn, decode, enc, info, make_value

KEYS = 10_000
FIELDS = 10
CONNECTIONS = 32
DEPTH = 16


def distribution():
    cumulative = []
    total = 0.0
    for i in range(KEYS):
        total += (i + 1) ** -0.99
        cumulative.append(total)
    return cumulative


def pick(rng, cumulative):
    return bisect.bisect_left(cumulative, rng.random() * cumulative[-1])


def key(i):
    return "rlorder:ycsb:%d" % i


def fields(generation):
    value = make_value(0, generation, 100)
    return [item for i in range(FIELDS) for item in ("f%d" % i, value)]


def writer(port, stop, output):
    conn = Conn(port)
    n = 0
    rng = random.Random(101)
    cumulative = distribution()
    try:
        while not stop.is_set():
            n += 1
            reply = conn.call("HSET", key(pick(rng, cumulative)), *fields(n))
            assert reply == b"0", reply
        output.put({"writer": n})
    except BaseException as exc:
        output.put({"error": "writer: " + repr(exc)})
        stop.set()
    finally:
        conn.sock.close()


def reader(index, port, stop, output):
    conn = Conn(port)
    rng = random.Random(7000 + index)
    cumulative = distribution()
    last = {}
    checked = repeated = 0
    try:
        while not stop.is_set():
            picks = [pick(rng, cumulative) for _ in range(DEPTH)]
            conn.sock.sendall(b"".join(enc("HGETALL", key(i)) for i in picks))
            for i in picks:
                reply = conn.reply()
                assert isinstance(reply, list) and len(reply) == 2 * FIELDS, (i, reply)
                assert set(reply[::2]) == {("f%d" % j).encode() for j in range(FIELDS)}, reply
                stamps = [decode(v) for v in reply[1::2]]
                assert all(s and s[2] for s in stamps), ("torn value", i, stamps)
                assert len({s[:2] for s in stamps}) == 1, ("torn HGETALL", i, stamps)
                generation = stamps[0][1]
                if i in last:
                    repeated += 1
                    assert generation >= last[i], ("same-key regression", index, i, last[i], generation)
                last[i] = generation
                checked += 1
        output.put({"reader": index, "checked": checked, "same_key_pairs": repeated})
    except BaseException as exc:
        output.put({"error": "reader %d: %r" % (index, exc)})
        stop.set()
    finally:
        conn.sock.close()


def ycsb_shape(a):
    admin = Conn(a.port)
    processes = []
    stop = mp.Event()
    output = mp.Queue()
    try:
        # Every campaign starts with fresh hashes. 100-byte values force hashtable encoding.
        for start in range(0, KEYS, 100):
            names = [key(i) for i in range(start, min(KEYS, start + 100))]
            admin.call("DEL", *names)
            admin.sock.sendall(b"".join(enc("HSET", name, *fields(0)) for name in names))
            assert all(admin.reply() == b"10" for _ in names)
        assert admin.call("OBJECT", "ENCODING", key(0)) == b"hashtable", "hash encoding did not arm"
        before = info(admin)
        assert before.get("read_local") == "1", "lane not armed"
        processes.append(mp.Process(target=writer, args=(a.port, stop, output)))
        for i in range(CONNECTIONS):
            processes.append(mp.Process(target=reader, args=(i, a.port, stop, output)))
        for process in processes:
            process.start()
        stop.wait(a.seconds)
        stop.set()
        messages = []
        deadline = time.monotonic() + 90
        while len(messages) < len(processes) and time.monotonic() < deadline:
            try:
                messages.append(output.get(timeout=1))
            except queue.Empty:
                if not any(p.is_alive() for p in processes):
                    break
        for process in processes:
            process.join(timeout=5)
        assert len(messages) == len(processes), ("missing client result", messages)
        assert not [m for m in messages if "error" in m], messages
        after = info(admin)
        counters = {k: int(after[k]) - int(before.get(k, 0)) for k in after
                    if k.startswith("read_local_hash_") and k not in
                    ("read_local_hash_view_count", "read_local_hash_view_bytes")}
        hits = counters["read_local_hash_hits"]
        fallbacks = counters["read_local_hash_fallbacks"]
        checked = sum(m.get("checked", 0) for m in messages)
        repeated = sum(m.get("same_key_pairs", 0) for m in messages)
        writes = sum(m.get("writer", 0) for m in messages)
        share = hits / max(1, checked)
        result = dict(cell="ycsb-shape", order="key",
                      keys=KEYS, fields=FIELDS, value_bytes=100, connections=CONNECTIONS,
                      pipeline=DEPTH, zipf=0.99, checked=checked, same_key_pairs=repeated,
                      writes=writes, same_key_regressions=0, local_share=share, counters=counters)
        print(json.dumps(result, sort_keys=True), flush=True)
        assert checked >= 10_000 and repeated >= 1000 and writes > 0, ("VACUOUS", result)
        # Reads without a view at parse time are ordinary owner reads and never enter
        # the hash fallback counters. The wire completions are the denominator.
        assert 0 <= hits <= checked and hits + fallbacks <= checked, ("overcounted HGETALL", result)
        assert share >= 0.20, ("VACUOUS: depth-16 hash views engaged below 20%", result)
        assert "read_local_hash_fallback_order_fence" not in counters, result
        return 0
    finally:
        stop.set()
        for process in processes:
            if process.pid is not None:
                process.join(timeout=1)
                if process.is_alive():
                    process.terminate()
                    process.join()
        admin.sock.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cell", choices=["ycsb-shape"])
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--seconds", type=float, default=6)
    args = parser.parse_args()
    assert args.seconds > 0
    return ycsb_shape(args)


if __name__ == "__main__":
    raise SystemExit(main())
