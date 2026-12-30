"""One private, six-worker SAVE and DEBUG RELOAD session. Run from the worktree root."""
from pathlib import Path
import subprocess
import tempfile

from _lib import debug_load, encode, wait_port_bindable, wait_ready


def image(c, n):
    rows = c.must("XRANGE", "s", "-", "+")
    assert len(rows) == n
    for i, row in enumerate(rows, 1):
        assert row == [f"{i}-0".encode(), [b"f", b"v"]], (i, row)
    meta = c.must("XINFO", "STREAM", "s")
    assert dict(zip(meta[::2], meta[1::2]))[b"length"] == n
    groups = c.must("XINFO", "GROUPS", "s")
    assert len(groups) == 1
    assert dict(zip(groups[0][::2], groups[0][1::2]))[b"pending"] == 8000
    return rows, meta, groups


def check(c):
    start = 1
    for n in (8000, 200000):
        while start <= n:
            stop = min(start + 512, n + 1)
            ids = [f"{i}-0".encode() for i in range(start, stop)]
            c.raw(b"".join(encode("XADD", "s", item, "f", "v") for item in ids))
            assert [c.read() for _ in ids] == ids
            start = stop
        if n == 8000:
            assert c.must("XGROUP", "CREATE", "s", "g", "0") == b"OK"
            pending = c.must("XREADGROUP", "GROUP", "g", "c", "STREAMS", "s", ">")
            assert len(pending[0][1]) == n
        before = image(c, n)
        assert c.must("SAVE") == b"OK"
        debug_load(c, timeout=120)
        assert image(c, n) == before
        print(f"PASS {n} XRANGE, XINFO STREAM and XINFO GROUPS", flush=True)


if __name__ == "__main__":
    port = 25237
    wait_port_bindable(port)
    with tempfile.TemporaryDirectory(dir="build") as directory:
        process = subprocess.Popen([
            "taskset", "-c", "176-181", "build/tomokv", "--port", str(port),
            "--bind", "127.0.0.1", "--dir", str(Path(directory).resolve()),
            "--shards", "16", "--save", "", "--enable-debug-command", "yes",
        ])
        try:
            conn = wait_ready("127.0.0.1", port, timeout=120, process=process)
            check(conn)
            conn.close()
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=30)
