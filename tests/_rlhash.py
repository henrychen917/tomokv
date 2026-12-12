"""Shared hash correctness helpers. No process launch and no rate assertions."""
import json
import subprocess
import threading
import time
import _lib


def stats(conn):
    table = _lib.info(conn, "stats")
    assert "read_local_hash_hits" in table, "NOT-CHECKED: hash read-local is not armed"
    return {k: int(v) for k, v in table.items() if k.startswith("read_local_hash_")}


def delta(before, after):
    return {k: after[k] - before.get(k, 0) for k in after}


def warm(conn, key):
    before = stats(conn)
    for attempt in range(16):
        value = conn.cmd("HGETALL", key)
        assert isinstance(value, list) and value, ("warm key must exist", key, value)
        after = stats(conn)
        if after["read_local_hash_hits"] > before["read_local_hash_hits"]:
            assert after["read_local_hash_view_count"] > 0, "NOT-CHECKED: no live view"
            return
    raise AssertionError("NOT-CHECKED: bounded view admission never produced a local hit")


def coexist(conn, keys):
    """True when every key serves a local read after all of them were warmed.
    The per-store view cache is direct-mapped (RLHASH-DESIGN risk 6) and the key
    hash seed changes per boot: two same-shard keys can share one slot, evict each
    other, and, when read alternately, never pass the doorkeeper. Batteries that
    need several simultaneously local keys select a pair that passes this check.
    """
    for key in keys:
        warm(conn, key)
    before = stats(conn)
    for key in keys:
        conn.cmd("HGETALL", key)
    return delta(before, stats(conn))["read_local_hash_hits"] == len(keys)


def token(n):
    return ("%020d" % n).encode()


def generation(value):
    assert isinstance(value, bytes) and len(value) == 20 and value.isdigit(), ("bad generation", value)
    return int(value)


def fields(n, value):
    return [item for i in range(n) for item in ("f%d" % i, value)]


def values(reply, count, command):
    assert isinstance(reply, list), (command, reply)
    if command == "HGETALL":
        assert len(reply) == count * 2 and len(set(reply[::2])) == count, reply
        reply = reply[1::2]
    assert len(reply) == count and all(v is not None for v in reply), reply
    nums = [generation(v) for v in reply]
    assert len(set(nums)) == 1, ("TORN-HASH", nums)
    return nums[0]


def control_unit(binary, row):
    if binary:
        # This is an invariant witness on the real production publisher, not a
        # synthetic FAIL based on which fault macro was compiled into the image.
        result = subprocess.run([binary, row], capture_output=True, text=True, timeout=60)
        print(result.stdout, end="")
        assert result.returncode == 0, result.stderr or result.stdout


def concurrent(host, port, writers, readers, *, seconds=2, min_checked=1000, max_seconds=30):
    admin = _lib.Conn(host, port)
    before = stats(admin)
    stop = threading.Event()
    lock = threading.Lock()
    totals = {"writes": 0, "checked": 0}
    errors = []

    def run(fn, label):
        c = _lib.Conn(host, port, timeout=10)
        try:
            def count(n=1):
                with lock:
                    totals[label] += n
            fn(c, stop, count)
        except BaseException as error:
            with lock:
                errors.append(repr(error))
            stop.set()
        finally:
            c.close()

    workers = [threading.Thread(target=run, args=(w, "writes")) for w in writers]
    workers += [threading.Thread(target=run, args=(r, "checked")) for r in readers]
    started = time.monotonic()
    for worker in workers:
        worker.start()
    try:
        while not stop.is_set():
            elapsed = time.monotonic() - started
            with lock:
                enough = totals["checked"] >= min_checked and totals["writes"] >= 10
            if (elapsed >= seconds and enough) or elapsed >= max_seconds:
                break
            stop.wait(.01)
    finally:
        stop.set()
        for worker in workers:
            worker.join(15)
    assert all(not w.is_alive() for w in workers), "worker deadline exceeded"
    after = stats(admin)
    admin.close()
    totals["counters"] = delta(before, after)
    totals["errors"] = errors
    print(json.dumps(totals, sort_keys=True), flush=True)
    assert not errors, errors
    assert totals["checked"] >= min_checked and totals["writes"] >= 10, "NOT-CHECKED: insufficient observations"
    assert totals["counters"]["read_local_hash_hits"] > 0, "NOT-CHECKED: no local hits during concurrent traffic"
    return totals


def fresh_campaign(run_once, attempts=3):
    """Only an unopened local-read window may be rearmed, on fresh key state.
    Semantic failures, worker errors, and setup failures are never retried.
    """
    for attempt in range(1, attempts + 1):
        try:
            return run_once()
        except AssertionError as error:
            if str(error) != "NOT-CHECKED: no local hits during concurrent traffic" or attempt == attempts:
                raise
            print("REARM fresh hash state after unopened local window %d/%d" % (attempt, attempts), flush=True)
    raise AssertionError("unreachable campaign completion")
