"""Directed B16 checks on an isolated server owned by this suite."""
import argparse
from contextlib import ExitStack, closing, contextmanager
from pathlib import Path
import subprocess
import sys
import tempfile

import _lib


def require(ok, why):
    if not ok:
        raise AssertionError(why)


@contextmanager
def server(args):
    host, port = "127.0.0.1", args.port
    _lib.wait_port_bindable(port)
    with tempfile.TemporaryDirectory(dir="build", prefix="clientbudget-") as directory:
        log = Path(directory, "server.log")
        cmd = ["taskset", "-c", args.cores, str(args.binary.resolve()),
               "--thread-mode", "fused", "--bind", host, "--port", str(port),
               "--shards", "16", "--dir", str(Path(directory).resolve()), "--save", "",
               "--net-io", args.engine, "--databases", str(args.databases),
               "--strict-order", str(args.strict), "--enable-debug-command", "yes"]
        if args.case == "netcap":
            cmd += ["--client-lb", "0"]
        elif args.case == "budget":
            cmd += ["--maxmemory-clients", "25%"]
        else:
            cmd += ["--atomic", str(args.atomic), "--read-local", "0"]
        with log.open("wb") as out:
            process = subprocess.Popen(cmd, stdout=out, stderr=subprocess.STDOUT)
        try:
            with closing(_lib.wait_ready(host, port, process=process, log_path=log)) as conn:
                yield conn
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(30)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            if process.returncode or sys.exc_info()[0]:
                print(log.read_text(errors="replace")[-2400:], file=sys.stderr)
            require(process.returncode == 0, f"server exit {process.returncode}")


def rows(admin):
    reply = admin.cmd("CLIENT", "LIST")
    require(isinstance(reply, bytes), reply)
    clients = (dict(x.split(b"=", 1) for x in line.split()) for line in reply.splitlines())
    return {int(c[b"id"]): int(c[b"tot-mem"]) for c in clients}


def policy(admin):
    def ok(conn, *args):
        reply = conn.cmd(*args)
        require(reply == b"OK", (args[0], reply))

    def limit():
        return _lib.info_int(admin, "server", "maxmemory_clients_limit")

    def charged():
        return _lib.info_int(admin, "memory", "mem_clients_normal")

    def evictions():
        return _lib.info_int(admin, "stats", "evicted_clients")

    def config(*pairs):
        ok(admin, "CONFIG", "SET", *pairs)

    def closed(conn):
        try:
            eof = conn.sock.recv(1)
        except ConnectionResetError:
            return True
        return not eof

    opt = "maxmemory-clients"
    ok(admin, "CLIENT", "NO-EVICT", "ON")
    require(admin.cmd("CONFIG", "GET", opt) == [opt.encode(), b"25%"], "boot percent")
    require(limit() == 0, "no percentage base")
    mib = 1 << 20
    config("maxmemory", "128mb")
    require(limit() == 32*mib, "boot setting survives a new base")
    config(opt, "50%", "maxmemory", "64mb")
    require(limit() == 32*mib, "joint change")
    failed = admin.cmd("CONFIG", "SET", "maxmemory", "256mb", opt, "101%")
    require(isinstance(failed, _lib.RespError) and limit() == 32*mib, "atomic refusal")
    config(opt, "5mb")
    require(limit() == 5*mib, "byte grammar")
    config(opt, 0, "maxmemory", 0)
    require(not limit() and not evictions(), "disabled")

    with closing(_lib.Conn(admin.host, admin.port, timeout=5)) as small, \
            closing(_lib.Conn(admin.host, admin.port, timeout=5)) as big:
        who, first, second = (c.cmd("CLIENT", "ID") for c in (admin, small, big))
        baseline = rows(admin)
        require(set(baseline) == {who, first, second}, "exactly three connections")
        key = b"watched" * 4096
        for c in (small, big):
            ok(c, "WATCH", key, key)
        held = rows(admin)
        require(held[first] > baseline[first]+len(key) and held[second] > baseline[second]+len(key),
                "both clients retain the watched name")
        ok(small, "UNWATCH")
        ok(big, "UNWATCH")
        # Hold two different queue sizes at rest. Require both to be visible
        # before changing the limit so an unopened window fails the test.
        for conn, amount in ((small, mib//4), (big, mib)):
            ok(conn, "MULTI")
            require(conn.cmd("SET", "queued", b"x"*amount) == b"QUEUED", "queue growth")

        def settled():
            live = rows(admin)
            combined = sum(live.values())
            stats = admin.cmd("MEMORY", "STATS")
            normal = dict(zip(stats[::2], stats[1::2]))[b"clients.normal"]
            return (live if live[second] > live[first] > live[who] and live[second] > mib
                    and live[first] > mib//4 and charged() == combined == normal else None)

        sizes = _lib.wait_until(settled, 5)
        require(sizes, ("client totals did not converge", rows(admin), charged()))
        config(opt, sum(sizes.values()) - sizes[second]//2)
        require(closed(big) and small.cmd("PING") == b"QUEUED", "largest eligible closes first")
        require(evictions() == 1 and set(rows(admin)) == {who, first}, "one eviction")
        # A peer must still be able to retire its oldest queued operation.
        require(small.cmd("EXEC") == [b"OK", b"PONG"], "oldest reply progress")
        config(opt, 0)
        ok(small, "CLIENT", "NO-EVICT", "ON")
        config(opt, 1)
        require(small.cmd("PING") == b"PONG" and evictions() == 1, "all exempt")
        small.send("CLIENT", "NO-EVICT", "OFF")
        require(_lib.wait_until(lambda: evictions() == 2, 5), "reconsider after exemption ends")
        config(opt, 0)
        require(_lib.wait_until(lambda: set(rows(admin)) == {who}, 5), "no stale catalog rows")
        ok(admin, "CONFIG", "RESETSTAT")
        require(evictions() == 0 and charged() > 0, "reset counter and retain live storage")
    print("PASS B16 boot, joint config, watch, aggregate, largest, progress and NO-EVICT")


def output(admin):
    # These commands can suspend on the first owner turn. Require the actual
    # resumption and the B6 close while the aggregate budget is over its cap.
    draws = (("SRANDMEMBER", "s"), ("HRANDFIELD", "h", "WITHVALUES"), ("ZRANDMEMBER", "z"))
    require(admin.cmd("SADD", "s", "x") == admin.cmd("HSET", "h", "x", "y") ==
            admin.cmd("ZADD", "z", 1, "x") == 1, "one member per collection")
    hard = len(admin.cmd("INFO", "STATS"))

    def stat(name):
        return _lib.info_int(admin, "stats", name)

    def limits(amount):
        require(admin.cmd("CONFIG", "SET", "client-output-buffer-limit",
                          f"normal {amount} 0 0") == b"OK", "output limit")

    with ExitStack() as stack:
        peers = [stack.enter_context(closing(_lib.Conn(admin.host, admin.port, timeout=5)))
                 for _ in draws]
        for c in [admin, *peers]:
            require(c.cmd("CLIENT", "NO-EVICT", "ON") == b"OK", "exempt from aggregate eviction")
        require(admin.cmd("CONFIG", "SET", "maxmemory-clients", 1) == b"OK", "finite cap")
        for peer, (verb, key, *tail) in zip(peers, draws):
            closes = stat("client_output_buffer_limit_disconnections")
            resumed = stat("long_yield_resumptions")
            limits(hard)
            peer.send(verb, key, -hard, *tail)
            try:
                require(not peer.sock.recv(1), (verb, "partial reply"))
            except ConnectionResetError:
                pass
            limits(0)
            require(stat("long_yield_resumptions") > resumed and not stat("long_yield_pins"),
                    (verb, "owner continuation and release"))
            require(stat("client_output_buffer_limit_disconnections") == closes + 1,
                    (verb, "exactly one B6 close"))
            print("PASS resumed output", verb)
        require(_lib.info_int(admin, "server", "maxmemory_clients_limit") == 1 and
                _lib.info_int(admin, "memory", "mem_clients_normal") > 1 and
                stat("evicted_clients") == 0 and admin.cmd("PING") == b"PONG",
                "only B6 closes while every client is exempt")
        print("PASS separate output and aggregate limits")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--binary", type=Path, default=Path("build/tomokv"))
    p.add_argument("--case", choices=("limits", "netcap", "climon", "budget", "output"), default="budget")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--cores", required=True)
    p.add_argument("--engine", choices=("uring", "epoll"), required=True)
    p.add_argument("--databases", type=int, default=1)
    p.add_argument("--strict", type=int, default=0)
    p.add_argument("--atomic", type=int, default=1)
    args = p.parse_args()
    with server(args) as admin:
        if args.case == "budget":
            policy(admin)
        elif args.case == "output":
            output(admin)
        else:
            admin.close()
            suite = Path(__file__).with_name(args.case + ".py")
            subprocess.run([sys.executable, "-B", str(suite), "127.0.0.1", str(args.port)], check=True)


if __name__ == "__main__":
    main()
