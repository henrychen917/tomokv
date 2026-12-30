"""Keep a separate exit status for each armed fault. No network listeners."""
import os
import signal
import socket
import subprocess
import sys


def cases():
    yield "database-wake", "uring"
    for schedule in ("adaptive-below", "adaptive-at", "adaptive-above", "adaptive-held"):
        yield schedule, "uring"
    for mode in ("ordinary", "r7"):
        yield "tls-slow-close", mode
        yield "tls-edge", mode
        yield "zero-close", mode
        for path in ("plain", "move", "msr", "msr-move", "tls", "poll"):
            for why in ("intr", "again"):
                yield "rx-" + path + "-" + why, mode
    for path in ("legacy", "loan", "tls"):
        yield "short-" + path, "epoll"
        yield "zero-" + path, "epoll"
        yield "zero-" + path + "-cq", "uring"


fatal = {"hard-enter": "io_uring", "idle-enter": "io_uring", "epoll": "epoll",
         "nested": "epoll", "timed": "epoll", "fallback": "ppoll", "mail": "ppoll",
         "invalid": "ppoll", "native-hard": "io_uring"}


def backend():
    for case in ("submit", "reap", "park", "pressure", "again", "empty", "nomem", "signals",
                 "interrupted", "expired", "native", *fatal):
        yield (case,)


def invoke(binary, args):
    kwargs = dict(capture_output=True, text=True, timeout=20, env={**os.environ, "LC_ALL": "C"})
    if not args[0].startswith("native"):
        return subprocess.run([binary, *args], **kwargs)
    peer, child = socket.socketpair()
    with peer, child:
        if args[0] == "native":
            peer.sendall(b"r")
        fd = child.fileno()
        result = subprocess.run([binary, *args, str(fd)], pass_fds=(fd,), **kwargs)
        child.close()
        peer.settimeout(5)
        expected = b"s" if args[0] == "native" else b""
        if peer.recv(2) != expected or peer.recv(1) != b"":
            raise AssertionError("missing EOF or wrong accepted send prefix")
        return result


def run(binary, args):
    try:
        result = invoke(binary, args)
    except (subprocess.TimeoutExpired, OSError, AssertionError) as exc:
        print("FAIL", *args, exc)
        return False
    if args[0] in fatal:
        error = ("Bad file descriptor" if args[0] in ("idle-enter", "invalid")
                 else "Input/output error")
        stopped = (result.returncode == -signal.SIGABRT and fatal[args[0]] in result.stderr
                   and error in result.stderr)
        print("PASS" if stopped else "FAIL", *args, "logged terminal stop" if stopped
              else f"exit={result.returncode} {result.stderr.strip()}")
        return stopped
    if result.returncode:
        why = (result.stderr.strip().split("\n")[-1] or
               (signal.Signals(-result.returncode).name if result.returncode < 0 else result.returncode))
        print("FAIL", *args, why)
        return False
    witness = " ".join(("PASS", *args))
    if witness not in result.stdout.splitlines():
        print("FAIL", *args, "missing completion witness")
        return False
    print(witness)
    return True


if __name__ == "__main__":
    rows = [run(sys.argv[1], args) for args in (backend() if "backend" in sys.argv[1] else cases())]
    print(sys.argv[1], sum(rows), "of", len(rows), "passed")
    sys.exit(not all(rows))
