#!/usr/bin/env python3
"""Directed cross-owner scripting battery. Usage: xscript.py HOST PORT [stage0]."""

import socket
import struct
import sys
import threading
import time


HOST, PORT = sys.argv[1], int(sys.argv[2])
MODE = sys.argv[3] if len(sys.argv) > 3 else "all"
FAIL = 0

class RespError:
    def __init__(self, message):
        self.message = message

    def __repr__(self):
        return "RespError(%r)" % self.message


def frame(*args):
    out = bytearray(b"*%d\r\n" % len(args))
    for arg in args:
        if isinstance(arg, str):
            arg = arg.encode()
        out += b"$%d\r\n" % len(arg) + arg + b"\r\n"
    return bytes(out)


class Resp:
    def __init__(self):
        self.sock = socket.create_connection((HOST, PORT), timeout=30)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.file = self.sock.makefile("rb")

    def close(self):
        self.file.close()
        self.sock.close()

    def read(self):
        line = self.file.readline()
        if not line:
            raise EOFError("server closed")
        marker = line[:1]
        if marker == b"+":
            return line[1:-2]
        if marker == b"-":
            return RespError(line[1:-2].decode(errors="replace"))
        if marker == b":":
            return int(line[1:-2])
        if marker == b"$":
            size = int(line[1:-2])
            if size == -1:
                return None
            value = self.file.read(size)
            if self.file.read(2) != b"\r\n":
                raise ValueError("bad bulk trailer")
            return value
        if marker == b"*":
            count = int(line[1:-2])
            if count == -1:
                return None
            return [self.read() for _ in range(count)]
        raise ValueError("unsupported RESP marker %r" % marker)

    def cmd(self, *args):
        self.sock.sendall(frame(*args))
        return self.read()


def note(label, passed, detail=""):
    global FAIL
    print(("  ok   " if passed else "  FAIL ") + label +
          ((" " + detail) if detail else ""), flush=True)
    if not passed:
        FAIL += 1


def same_owner_pair(client):
    buckets = {}
    for index in range(4096):
        key = "xscript:watch:%d" % index
        owner = client.cmd("DEBUG", "SHARD", key)
        if not isinstance(owner, int):
            raise AssertionError("DEBUG SHARD is required, got %r" % (owner,))
        bucket = buckets.setdefault(owner, [])
        bucket.append(key)
        if len(bucket) == 2:
            return owner, bucket
    raise AssertionError("no same-owner key pair in 4096 candidates")


def geometry(client):
    by_owner = {}
    for index in range(20000):
        key = "xscript:key:%d" % index
        owner = client.cmd("DEBUG", "SHARD", key)
        if not isinstance(owner, int):
            raise AssertionError("DEBUG SHARD is required, got %r" % (owner,))
        by_owner.setdefault(owner, []).append(key)
        if len(by_owner) >= 8 and max(map(len, by_owner.values())) >= 8:
            break
    if len(by_owner) < 8:
        raise AssertionError("need eight distinct owners, found %r" % sorted(by_owner))
    distinct = [by_owner[owner][0] for owner in sorted(by_owner)[:8]]
    same = next(keys[:8] for keys in by_owner.values() if len(keys) >= 8)
    return distinct, same


def stats(client):
    raw = client.cmd("INFO", "STATS")
    if not isinstance(raw, bytes):
        raise AssertionError("INFO STATS returned %r" % (raw,))
    out = {}
    for line in raw.split(b"\r\n"):
        if b":" not in line:
            continue
        name, value = line.split(b":", 1)
        try:
            out[name.decode()] = int(value)
        except ValueError:
            pass
    return out


def cross_script(client, keys, values):
    source = ("local r={} for i=1,#KEYS do "
              "redis.call('SET',KEYS[i],ARGV[i]); r[i]=redis.call('GET',KEYS[i]) "
              "end return r")
    return client.cmd("EVAL", source, str(len(keys)), *keys, *values)


def wait_for(client, counter, target, seconds=20.0):
    """Poll a mechanism counter instead of sleeping on a guess."""
    deadline = time.time() + seconds
    while time.time() < deadline:
        value = stats(client).get(counter, 0)
        if value >= target:
            return value
        time.sleep(0.002)
    return stats(client).get(counter, 0)


def settle(client, seconds=10.0):
    """Wait until no reservation is outstanding, then return the live count.

    1.1: an optimistic activation reserves keys (script_intents_live); a claim-first activation
    claims them (atomic_txn_intents_live, reclaimed lazily by the owner). Both must reach zero.
    A missing gauge is returned as -1, never as zero."""
    deadline = time.time() + seconds
    live = None
    while time.time() < deadline:
        current = stats(client)
        gauges = [current.get(name) for name in ("script_intents_live", "atomic_txn_intents_live")]
        live = -1 if None in gauges else sum(gauges)
        if live == 0:
            return 0
        time.sleep(0.005)
    return live


def delta(after, before, name):
    return after.get(name, 0) - before.get(name, 0)


# 1.1 dispatch: a writing multi-shard script claims its keys first; the optimistic protocol
# (PIN/READ/RUN/VALIDATE/APPLY, the reservation sub-wave, OCC retries, escalation) is chosen only
# for a script whose identity carries a READ-ONLY hint on the connection's IO thread. A hint is
# learned when a run of that script retires without writing, and corrected by the first run that
# writes. seed_readonly_hint() runs the non-writing form on the SAME connection so that its next
# writing call takes the optimistic path; the caller proves it with script_readonly_hint_uses.
def seed_readonly_hint(client, source, keys, *argv):
    return client.cmd("EVAL", source, str(len(keys)), *keys, *argv)


# A retirement that did not write -- including one that raised an error -- teaches a read-only
# hint for that script identity on its IO thread, so the next run of the same source would take
# the optimistic path. Exit paths that must claim first therefore run a source that is new to the
# server on every battery run (a trailing Lua comment changes the identity, not the program).
RUN_NONCE = "%d" % time.time_ns()


def cold(source):
    return source + " -- xscript " + RUN_NONCE


# The counterexample's script, made conditional so it can be seeded: ARGV[1] == 'w' writes.
HINTED_CUT = ("local a = redis.call('GET', KEYS[1]) "
              "local b = redis.call('GET', KEYS[2]) "
              "if ARGV[1] == 'w' then redis.call('SET', KEYS[1], a .. '/' .. b) end "
              "return {a, b}")


# THE COUNTEREXAMPLE FROM AMENDMENT 1, AS A DIRECTED TEST.
#
# The refuted assumption was that staging alone leaves a tripwire on an ordinary declared key. It
# does not, so a plain write landing between admission and an owner's gather was invisible: that
# owner read a value that never existed at the advertised cut, while the coordinator's own key had
# already been read from before the write. The reservation sub-wave exists to force that write
# through MVCC.
#
# The park is placed exactly in that interval and the racing write is issued only after the
# coordinator's own gather has provably completed (counter-polled, not slept), so the two declared
# keys are read on opposite sides of the write. Three independent things then have to be true, and
# each of them is zero on `make noreserve`:
#   * the pair the activation observed is a CUT, never one key from before and one from after;
#   * script_write_tickets_forced rose  -- the write was actually forced through MVCC;
#   * script_group_occ_retries rose     -- validation actually detected it.
#
# 1.1 (claim11b, decision b): a writing two-owner script claims its keys first, so a plain write
# can no longer land between its reservation and its gather -- it waits for the claim instead
# (tests/xscript_claimfirst.py proves that, next to this battery). The reservation sub-wave and
# its read-set validation still exist on the optimistic path, which 1.1 takes for a script that
# carries a warm read-only hint. The counterexample therefore runs on that form: the runner seeds
# the hint with the non-writing call, and every check additionally requires the writing call to
# have been dispatched from the hint (script_readonly_hint_uses +1, script_claim_first_starts +0).
def reservation_counterexample():
    admin, runner, writer = Resp(), Resp(), Resp()
    try:
        distinct, _ = geometry(admin)
        coordinator, other = distinct[0], distinct[1]
        source = HINTED_CUT
        optimistic = ("script_readonly_hint_uses", "script_claim_first_starts")

        # ZERO CONTROL. Same script, same keys, no racing write and no park: the detectors below
        # must all report nothing, or they are not detectors.
        admin.cmd("MSET", coordinator, "pre", other, "pre")
        seeded = seed_readonly_hint(runner, source, (coordinator, other), "r")
        before = stats(admin)
        quiet = runner.cmd("EVAL", source, "2", coordinator, other, "w")
        after = stats(admin)
        dispatch = [delta(after, before, name) for name in optimistic]
        live = settle(admin)
        note("zero control: uncontended activation reserves both keys and retries nothing",
             seeded == [b"pre", b"pre"] and quiet == [b"pre", b"pre"] and dispatch == [1, 0] and
             delta(after, before, "script_keys_armed") == 2 and
             delta(after, before, "script_write_tickets_forced") == 0 and
             delta(after, before, "script_group_occ_retries") == 0 and live == 0,
             "seed=%r reply=%r hinted/claim-first=%r armed=+%d forced=+%d retries=+%d live=%d" % (
                 seeded, quiet, dispatch, delta(after, before, "script_keys_armed"),
                 delta(after, before, "script_write_tickets_forced"),
                 delta(after, before, "script_group_occ_retries"), live))

        admin.cmd("MSET", coordinator, "pre", other, "pre")
        # The zero control's write corrected the hint to "writing": seed it again.
        seeded = seed_readonly_hint(runner, source, (coordinator, other), "r")
        armed = admin.cmd("DEBUG", "SCRIPT-STAGE-DEFER", "400000") == b"OK"
        before = stats(admin)
        observed = []

        def activation():
            observed.append(runner.cmd("EVAL", source, "2", coordinator, other, "w"))

        thread = threading.Thread(target=activation)
        thread.start()
        # The coordinator's own gather is never parked, so this counter reaching +1 means KEYS[1]
        # has already been read while KEYS[2]'s owner is still held in the window.
        gathered = wait_for(admin, "script_stage_owner_tasks",
                            before.get("script_stage_owner_tasks", 0) + 1)
        raced = [writer.cmd("SET", coordinator, "post"), writer.cmd("SET", other, "post")]
        thread.join(60)
        alive = thread.is_alive()
        admin.cmd("DEBUG", "SCRIPT-STAGE-DEFER", "0")
        after = stats(admin)
        reply = observed[0] if observed else None
        final = admin.cmd("MGET", coordinator, other)
        dispatch = [delta(after, before, name) for name in optimistic]

        note("counterexample harness ran (park armed, racing writes accepted)",
             seeded == [b"pre", b"pre"] and armed and not alive and raced == [b"OK", b"OK"] and
             gathered >= before.get("script_stage_owner_tasks", 0) + 1 and dispatch == [1, 0],
             "seed=%r armed=%r alive=%r raced=%r gathered=%d hinted/claim-first=%r" % (
                 seeded, armed, alive, raced, gathered, dispatch))
        note("plain write into the reservation window is forced through MVCC",
             after.get("script_write_tickets_forced", 0) -
             before.get("script_write_tickets_forced", 0) >= 1,
             "forced=+%d" % (after.get("script_write_tickets_forced", 0) -
                             before.get("script_write_tickets_forced", 0)))
        note("that write is DETECTED by read-set validation",
             after.get("script_group_occ_retries", 0) -
             before.get("script_group_occ_retries", 0) >= 1,
             "retries=+%d" % (
                 after.get("script_group_occ_retries", 0) -
                 before.get("script_group_occ_retries", 0)))
        note("the activation observed a cut, not one key from each side of the write",
             reply in ([b"pre", b"pre"], [b"post", b"post"]), repr(reply))
        note("the racing writes survive and the activation composes on top of them",
             final == [b"post/post", b"post"] or final == [b"pre/pre", b"post"],
             repr(final))
        live = settle(admin)
        note("every reservation was released", live == 0,
             "live=%d armed=%d released=%d" % (live, after.get("script_keys_armed", 0),
                                               after.get("script_keys_released", 0)))
    finally:
        admin.cmd("DEBUG", "SCRIPT-STAGE-DEFER", "0")
        admin.close()
        runner.close()
        writer.close()


# An armed key whose activation died would arm every later write to it forever. Each arm below is
# a different way to die; all of them must land back on zero outstanding reservations, and the
# proof that the check is not vacuous is the counter rising in the first place.
#
# 1.1 (claim11b, decision a): every exit below is a writing or never-hinted multi-shard script, so
# it CLAIMS its keys first: script_claim_first_starts +1 and one claim anchor per participant shard
# (atomic_txn_intents +2 for this two-owner pair). A claim whose activation died would make every
# later write to its key wait forever, so each exit must return both live gauges (claims and
# optimistic reservations) to zero. The drop is held with SCRIPT-APPLY-DEFER: claimed, run, not
# applied -- the claim-first counterpart of the old gather park.
def held_activation(client, before, seconds=5.0):
    """Poll until one claim-first activation is claimed and run but has not retired."""
    deadline = time.time() + seconds
    while time.time() < deadline:
        now = stats(client)
        if (delta(now, before, "script_run_attempts") >= 1 and
                now.get("atomic_txn_intents_live", 0) > 0 and now.get("atomic_inflight", 0) > 0 and
                delta(now, before, "script_claim_first_commits") == 0):
            return True, now
        time.sleep(0.002)
    return False, stats(client)


def reservation_release_paths():
    admin = Resp()
    try:
        distinct, _ = geometry(admin)
        pair = distinct[:2]
        checks = []
        claimed = ("script_claim_first_starts", "atomic_txn_intents")

        def arm(label, fired, before, want):
            live = settle(admin)
            after = stats(admin)
            checks.append((label, fired, live, [delta(after, before, name) for name in claimed],
                           want))

        admin.cmd("MSET", pair[0], "a", pair[1], "b")

        before = stats(admin)
        failed = admin.cmd(
            "EVAL", cold("redis.call('SET',KEYS[1],'kept'); error('boom')"), "2", *pair)
        arm("script raised a runtime error",
            isinstance(failed, RespError) and "boom" in failed.message, before, [1, 2])

        before = stats(admin)
        runner = Resp()
        result = []
        old_limit = admin.cmd("CONFIG", "GET", "busy-reply-threshold")[1]
        assert admin.cmd("CONFIG", "SET", "busy-reply-threshold", "50") == b"OK"
        job = threading.Thread(target=lambda: result.append(runner.cmd(
            "EVAL", cold("redis.call('GET',KEYS[1]); while true do end"), "2", *pair)))
        job.start()
        time.sleep(.1)
        assert admin.cmd("SCRIPT", "KILL") == b"OK"
        job.join(10)
        assert not job.is_alive()
        runner.close()
        assert admin.cmd("CONFIG", "SET", "busy-reply-threshold", old_limit) == b"OK"
        runaway = result[0]
        arm("script killed explicitly",
            isinstance(runaway, RespError) and "Script killed by user" in runaway.message,
            before, [1, 2])

        before = stats(admin)
        undeclared = admin.cmd(
            "EVAL", cold("return redis.call('GET','xscript:release:undeclared')"), "2", *pair)
        arm("script touched an undeclared key",
            isinstance(undeclared, RespError) and "undeclared key" in undeclared.message,
            before, [1, 2])

        # A source that will not compile is refused at route time, before the group is admitted, so
        # it must reserve NOTHING. Stated as an exact expectation rather than a loose floor: an arm
        # that quietly stopped reserving is the failure this whole function exists to catch.
        before = stats(admin)
        compile_error = admin.cmd("EVAL", "this is not lua", "2", *pair)
        arm("script failed to compile (refused before dispatch)",
            isinstance(compile_error, RespError), before, [0, 0])

        # CONNECTION DROP. The hold keeps the activation claimed and run but not applied, so the
        # socket really closes while its declared keys are claimed on their owners.
        admin.cmd("MSET", pair[0], "a", pair[1], "b")
        before = stats(admin)
        held = admin.cmd("DEBUG", "SCRIPT-APPLY-DEFER", "400000") == b"OK"
        dropper = Resp()
        dropper.sock.sendall(frame(
            "EVAL", "redis.call('SET',KEYS[1],'gone'); redis.call('SET',KEYS[2],'gone'); return 1",
            "2", *pair))
        in_flight, _ = held_activation(admin, before)
        dropper.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                struct.pack("ii", 1, 0))
        dropper.close()
        admin.cmd("DEBUG", "SCRIPT-APPLY-DEFER", "0")
        arm("client vanished mid-activation", held and in_flight, before, [1, 2])
        dropped = admin.cmd("MGET", *pair)

        after = stats(admin)
        for label, fired, live, got, want in checks:
            note("reservation released after: %s" % label,
                 fired and live == 0 and got == want,
                 "fired=%r live=%r claim-first/claims=+%r (want +%r)" % (fired, live, got, want))
        # The activation had already run: like Redis it applies in full, never half.
        note("an activation whose client vanished applies all or nothing",
             dropped in ([b"gone", b"gone"], [b"a", b"b"]), repr(dropped))
        live = settle(admin)
        note("armed == released across every exit path",
             live == 0 and after.get("script_keys_armed", 0) == after.get("script_keys_released", 0),
             "live=%d armed=%d released=%d" % (live, after.get("script_keys_armed", 0),
                                               after.get("script_keys_released", 0)))
        # A claimed (or reserved) key that was never released would keep making every later write
        # wait for it (or force it through MVCC).
        before = stats(admin)
        for index in range(20):
            admin.cmd("SET", pair[index % 2], "after-%d" % index)
        after = stats(admin)
        note("a released key stops arming later plain writes",
             delta(after, before, "atomic_txn_writer_marks") == 0 and
             delta(after, before, "script_write_tickets_forced") == 0,
             "writer_marks=+%d forced=+%d" % (delta(after, before, "atomic_txn_writer_marks"),
                                             delta(after, before, "script_write_tickets_forced")))
    finally:
        admin.cmd("DEBUG", "SCRIPT-APPLY-DEFER", "0")
        admin.close()


# The cut-slot reservation exists so scripts cannot starve MGET/MSET/EXEC of snapshot registrations
# on an IO thread. Hold more than four activations per IO owner: an owner receiving its fifth
# must refuse it with -BUSY rather than stopping
# the parse pass. Many connections are used because the IO thread a connection lands on is not
# selectable from here; the refusal counter is the proof the arm actually fired.
def cut_window_fifo():
    admin = Resp()
    info = dict(line.split(":", 1) for line in admin.cmd("INFO", "SERVER").decode().splitlines()
                if ":" in line)
    io_threads = int(info.get("client_threads", info.get("io_threads", "0")))
    if io_threads < 1:
        raise AssertionError("INFO server omitted the serving thread count")
    clients = [Resp() for _ in range(4 * io_threads + 1)]
    try:
        distinct, _ = geometry(admin)
        pair = distinct[:2]
        admin.cmd("MSET", pair[0], "w", pair[1], "w")
        source_ro = "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}"

        # ZERO CONTROL, same boot and connections, issued ONE AT A TIME so at most one cut
        # is registered at any moment. Assert the actual replies: the historical
        # refusal counters have no production callers and cannot witness a defect.
        control = [client.cmd("EVAL", source_ro, "2", *pair) for client in clients]
        note("zero control: unheld activations are never window-refused",
             all(r == [b"w", b"w"] for r in control),
             "bad=%r" % ([r for r in control if r != [b"w", b"w"]][:2],))

        for attempt in range(3):
            before = stats(admin)
            admin.cmd("DEBUG", "SCRIPT-STAGE-DEFER", "500000")
            for client in clients:
                client.sock.sendall(frame("EVAL", source_ro, "2", *pair))
            replies = [client.read() for client in clients]
            admin.cmd("DEBUG", "SCRIPT-STAGE-DEFER", "0")
            after = stats(admin)
            busy = [r for r in replies if isinstance(r, RespError) and r.message.startswith("BUSY ")]
            good = [r for r in replies if r == [b"w", b"w"]]
            other = [r for r in replies
                     if not (r in ([b"w", b"w"],) or
                             (isinstance(r, RespError) and r.message.startswith("BUSY ")))]
            if after.get("script_crossshard_window_waits", 0) > before.get("script_crossshard_window_waits", 0):
                break
            if settle(admin) != 0:
                raise AssertionError("cut-slot re-arm leaked script intents")
            for client in clients:
                client.close()
            clients = [Resp() for _ in range(4 * io_threads + 1)]
        note("cut-slot FIFO queues and never refuses",
             not busy and
             after.get("script_crossshard_window_waits", 0) > before.get("script_crossshard_window_waits", 0))
        note("every FIFO waiter receives its snapshot reply",
             not other and len(good) == len(clients),
             "ok=%d busy=%d other=%r" % (len(good), len(busy), other[:2]))
        note("a refused activation reserves nothing and leaks nothing", settle(admin) == 0,
             "armed=%d released=%d" % (after.get("script_keys_armed", 0),
                                       after.get("script_keys_released", 0)))
    finally:
        admin.cmd("DEBUG", "SCRIPT-STAGE-DEFER", "0")
        for client in clients:
            client.close()
        admin.close()


def watch_declared_keys_only():
    watcher, writer = Resp(), Resp()
    try:
        owner, (declared, argument) = same_owner_pair(writer)
        writer.cmd("DEL", declared, argument)

        quiet_ok = watcher.cmd("WATCH", argument) == b"OK"
        quiet_ok &= writer.cmd(
            "EVAL", "return redis.call('SET',KEYS[1],ARGV[1])",
            "1", declared, "value", argument) == b"OK"
        quiet_ok &= watcher.cmd("MULTI") == b"OK"
        quiet_ok &= watcher.cmd("GET", argument) == b"QUEUED"
        quiet = watcher.cmd("EXEC")
        quiet_ok &= quiet == [None]

        fired_ok = watcher.cmd("WATCH", declared) == b"OK"
        fired_ok &= writer.cmd(
            "EVAL", "return redis.call('SET',KEYS[1],ARGV[1])",
            "1", declared, "changed", argument) == b"OK"
        fired_ok &= watcher.cmd("MULTI") == b"OK"
        fired_ok &= watcher.cmd("GET", declared) == b"QUEUED"
        fired = watcher.cmd("EXEC")
        fired_ok &= fired is None

        note("WATCH ignores script ARGV on the same owner", quiet_ok,
             "owner=%d reply=%r" % (owner, quiet))
        note("WATCH detector fires for the script's declared key", fired_ok,
             "owner=%d reply=%r" % (owner, fired))
    finally:
        watcher.close()
        writer.close()


def core_semantics():
    admin = Resp()
    try:
        distinct, same = geometry(admin)
        admin.cmd("DEL", *(distinct + same))

        before = stats(admin)
        same_values = ["same:%d" % i for i in range(8)]
        same_reply = cross_script(admin, same, same_values)
        after_same = stats(admin)
        note("eight-key same-owner control stays local",
             same_reply == [value.encode() for value in same_values] and
             after_same.get("script_crossshard_activations", 0) ==
             before.get("script_crossshard_activations", 0),
             "cross_delta=%d" % (after_same.get("script_crossshard_activations", 0) -
                                  before.get("script_crossshard_activations", 0)))

        phase_before = stats(admin)
        for count in (2, 4, 8):
            keys = distinct[:count]
            values = ["value:%d:%d" % (count, i) for i in range(count)]
            reply = cross_script(admin, keys, values)
            observed = admin.cmd("MGET", *keys)
            note("%d-key cross-owner write/read" % count,
                 reply == [value.encode() for value in values] and observed == reply,
                 "owners=%r" % [admin.cmd("DEBUG", "SHARD", key) for key in keys])
        phase_after = stats(admin)
        # 1.1 (claim11b, decision a): these three writing scripts claim first, so their waves are
        # PLACE(+READ), RUN and one APPLY; a VALIDATE wave would mean an optimistic run (the claims
        # make validation unnecessary). Exactly three claim-first starts and commits, one Lua run
        # each, and no VALIDATE owner task.
        required = ("script_stage_owner_tasks", "script_onewave_place_invocations",
                    "script_run_attempts", "script_apply_owner_tasks",
                    "script_crossshard_activations", "script_group_commits",
                    "script_staged_bytes_total", "script_claim_first_starts",
                    "script_claim_first_commits")
        deltas = {name: delta(phase_after, phase_before, name)
                  for name in required + ("script_validate_owner_tasks",)}
        note("STAGE/RUN/VALIDATE/APPLY counters all fired",
             all(deltas[name] > 0 for name in required) and
             deltas["script_claim_first_starts"] == deltas["script_claim_first_commits"] == 3 and
             deltas["script_run_attempts"] == 3 and deltas["script_validate_owner_tasks"] == 0,
             "claim-first PLACE/RUN/APPLY, no VALIDATE: %r" % deltas)
        # Decision b: the optimistic STAGE/RUN/VALIDATE/APPLY waves still exist for a writing call
        # dispatched from a warm read-only hint (seeded on this connection with the 'r' form).
        hinted = ("local r={} for i=1,#KEYS do if ARGV[1]=='w' then "
                  "redis.call('SET',KEYS[i],'hinted:'..i) end r[i]=redis.call('GET',KEYS[i]) "
                  "end return r")
        keys = distinct[:4]
        seeded = admin.cmd("EVAL", hinted, str(len(keys)), *keys, "r")
        hint_before = stats(admin)
        written = admin.cmd("EVAL", hinted, str(len(keys)), *keys, "w")
        hint_after = stats(admin)
        optimistic = ("script_readonly_hint_uses", "script_stage_owner_tasks",
                      "script_run_attempts", "script_validate_owner_tasks",
                      "script_apply_owner_tasks", "script_keys_armed")
        hint_deltas = {name: delta(hint_after, hint_before, name)
                       for name in optimistic + ("script_claim_first_starts",)}
        note("hinted optimistic writer still fires STAGE/RUN/VALIDATE/APPLY",
             seeded == [("value:8:%d" % i).encode() for i in range(len(keys))] and
             written == [("hinted:%d" % (i + 1)).encode() for i in range(len(keys))] and
             all(hint_deltas[name] > 0 for name in optimistic) and
             hint_deltas["script_readonly_hint_uses"] == 1 and
             hint_deltas["script_claim_first_starts"] == 0,
             "seed=%r reply=%r deltas=%r" % (seeded, written, hint_deltas))

        ryow = admin.cmd(
            "EVAL",
            "redis.call('SET',KEYS[1],'new-a'); redis.call('SET',KEYS[2],'new-b'); "
            "return {redis.call('GET',KEYS[2]),redis.call('GET',KEYS[1])}",
            "2", distinct[0], distinct[1])
        note("cross script reads its own writes", ryow == [b"new-b", b"new-a"], repr(ryow))

        admin.cmd("MSET", distinct[0], "old-a", distinct[1], "old-b")
        failed = admin.cmd(
            "EVAL", "redis.call('SET',KEYS[1],'kept'); error('after write')",
            "2", distinct[0], distinct[1])
        retained = admin.cmd("MGET", distinct[0], distinct[1])
        note("failed cross script keeps its prefix effects",
             isinstance(failed, RespError) and "after write" in failed.message and
             retained == [b"kept", b"old-b"],
             "error=%r values=%r" % (failed, retained))

        undeclared = "xscript:undeclared"
        admin.cmd("SET", undeclared, "secret")
        refused = admin.cmd(
            "EVAL", "return redis.call('GET',ARGV[1])", "2",
            distinct[0], distinct[1], undeclared)
        note("undeclared key remains an explicit refusal",
             isinstance(refused, RespError) and
             refused.message.startswith("ERR Script attempted to access an undeclared key"),
             repr(refused))

        # Exercise all six public script forms across the same proven-distinct geometry. The
        # read-only controls also prove they consume no commit ticket or APPLY work.
        pair = distinct[:2]
        sha_source = ("redis.call('SET',KEYS[1],ARGV[1]); "
                      "redis.call('SET',KEYS[2],ARGV[2]); "
                      "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}")
        sha = admin.cmd("SCRIPT", "LOAD", sha_source)
        evalsha = admin.cmd("EVALSHA", sha, "2", *pair, "sha-left", "sha-right")

        library = ("#!lua name=xscript_surface\n"
                   "redis.register_function{function_name='xscript_put2', "
                   "callback=function(keys,args) "
                   "redis.call('SET',keys[1],args[1]); "
                   "redis.call('SET',keys[2],args[2]); "
                   "return {redis.call('GET',keys[1]),redis.call('GET',keys[2])} end}\n"
                   "redis.register_function{function_name='xscript_get2', "
                   "callback=function(keys,args) "
                   "return {redis.call('GET',keys[1]),redis.call('GET',keys[2])} end, "
                   "flags={'no-writes'}}\n")
        loaded = admin.cmd("FUNCTION", "LOAD", "REPLACE", library)
        fcall = admin.cmd("FCALL", "xscript_put2", "2", *pair, "fn-left", "fn-right")
        note("EVALSHA and FCALL cross-owner write forms",
             isinstance(sha, bytes) and len(sha) == 40 and
             evalsha == [b"sha-left", b"sha-right"] and
             loaded == b"xscript_surface" and fcall == [b"fn-left", b"fn-right"],
             "evalsha=%r fcall=%r" % (evalsha, fcall))

        ro_source = "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}"
        ro_sha = admin.cmd("SCRIPT", "LOAD", ro_source)
        ro_before = stats(admin)
        eval_ro = admin.cmd("EVAL_RO", ro_source, "2", *pair)
        evalsha_ro = admin.cmd("EVALSHA_RO", ro_sha, "2", *pair)
        fcall_ro = admin.cmd("FCALL_RO", "xscript_get2", "2", *pair)
        ro_after = stats(admin)
        expected_ro = [b"fn-left", b"fn-right"]
        note("EVAL_RO, EVALSHA_RO, and FCALL_RO cross-owner forms",
             eval_ro == expected_ro and evalsha_ro == expected_ro and fcall_ro == expected_ro,
             "eval=%r evalsha=%r fcall=%r" % (eval_ro, evalsha_ro, fcall_ro))
        note("read-only cross scripts allocate no group ticket or APPLY wave",
             ro_after.get("script_crossshard_activations", 0) -
             ro_before.get("script_crossshard_activations", 0) == 3 and
             ro_after.get("script_group_commits", 0) ==
             ro_before.get("script_group_commits", 0) and
             ro_after.get("script_apply_owner_tasks", 0) ==
             ro_before.get("script_apply_owner_tasks", 0) and
             ro_after.get("script_validate_owner_tasks", 0) ==
             ro_before.get("script_validate_owner_tasks", 0),
             "activation=+%d commits=+%d apply=+%d validate=+%d" % (
                 ro_after.get("script_crossshard_activations", 0) -
                 ro_before.get("script_crossshard_activations", 0),
                 ro_after.get("script_group_commits", 0) -
                 ro_before.get("script_group_commits", 0),
                 ro_after.get("script_apply_owner_tasks", 0) -
                 ro_before.get("script_apply_owner_tasks", 0),
                 ro_after.get("script_validate_owner_tasks", 0) -
                 ro_before.get("script_validate_owner_tasks", 0)))

        # Stage 1 deliberately leaves nested composition to the next reviewable commit.
        admin.cmd("DEL", *pair)
        queued = admin.cmd("MULTI") == b"OK"
        queued &= admin.cmd("EVAL", "return redis.call('MSET',KEYS[1],'x',KEYS[2],'y')",
                            "2", *pair) == b"QUEUED"
        nested = admin.cmd("EXEC")
        note("Stage-1 cross script inside MULTI is explicitly refused",
             queued and len(nested) == 1 and isinstance(nested[0], RespError) and
             nested[0].message == "CROSSSLOT Keys in request don't hash to the same slot" and
             admin.cmd("MGET", *pair) == [None, None], repr(nested))
    finally:
        admin.close()


def contention_and_deadlock():
    admin = Resp()
    distinct, _ = geometry(admin)
    keys = distinct[:4]
    source = "for i=1,#KEYS do redis.call('INCR',KEYS[i]) end return 1"

    # Directed OCC collision. Only the first script captures the existing stage defer. Its
    # coordinator gather proves the cut is pinned; the reverse script then commits while all
    # its other gathers remain parked. Exact stage/run counters on BOTH sides of that commit
    # reject an expired window. With no concurrent certifier, its restart must be validation.
    #
    # 1.1 (claim11b, decision b): an OCC restart exists only on the optimistic path, so the parked
    # runner is a conditional writer dispatched from a warm read-only hint it seeded itself
    # (script_readonly_hint_uses +1). The reverse rival is the unconditional writer: it claims
    # first (script_claim_first_starts +1), so this also proves an optimistic validation detects a
    # claim-first commit that landed inside its pinned cut.
    hinted = "if ARGV[1]=='w' then for i=1,#KEYS do redis.call('INCR',KEYS[i]) end end return 1"
    admin.cmd("DEL", *keys)
    admin.cmd("MSET", *sum(([key, "0"] for key in keys), []))
    runner, rival = Resp(), Resp()
    observed, directed_errors = [], []
    thread = None
    retry_delta = 0
    dispatch = None
    directed_ok = False
    try:
        seeded = seed_readonly_hint(runner, hinted, keys, "r")
        if seeded != 1:
            raise AssertionError("hint seed failed: %r" % (seeded,))
        before = stats(admin)
        required = ("script_stage_owner_tasks", "script_run_attempts", "script_group_occ_retries",
                    "script_readonly_hint_uses", "script_claim_first_starts")
        if any(name not in before for name in required):
            raise AssertionError("missing directed collision counters")
        if admin.cmd("DEBUG", "SCRIPT-STAGE-DEFER", "1000000") != b"OK":
            raise AssertionError("could not arm SCRIPT-STAGE-DEFER")

        def parked_script():
            try:
                observed.append(runner.cmd("EVAL", hinted, str(len(keys)), *keys, "w"))
            except Exception as exc:
                directed_errors.append(str(exc))

        thread = threading.Thread(target=parked_script, daemon=True)
        thread.start()
        gathered = wait_for(admin, "script_stage_owner_tasks",
                            before["script_stage_owner_tasks"] + 1)
        staged = stats(admin)
        if (gathered != before["script_stage_owner_tasks"] + 1 or
                staged["script_stage_owner_tasks"] != gathered or
                staged["script_run_attempts"] != before["script_run_attempts"]):
            raise AssertionError("first script did not remain in its stage window: "
                                 "stage=+%d run=+%d hinted=+%d" % (
                                     staged["script_stage_owner_tasks"] -
                                     before["script_stage_owner_tasks"],
                                     staged["script_run_attempts"] - before["script_run_attempts"],
                                     delta(staged, before, "script_readonly_hint_uses")))
        # Disarming affects future activations; the first one's captured deadline stays live.
        admin.cmd("DEBUG", "SCRIPT-STAGE-DEFER", "0")
        raced = rival.cmd("EVAL", source, str(len(keys)), *reversed(keys))
        committed = stats(admin)
        if (raced != 1 or observed or
                committed["script_stage_owner_tasks"] != gathered + len(keys) or
                committed["script_run_attempts"] != before["script_run_attempts"] + 1 or
                committed["script_group_occ_retries"] != before["script_group_occ_retries"]):
            raise AssertionError("opposite-order commit missed the held stage: reply=%r "
                                 "stage=+%d run=+%d retries=+%d" % (
                                     raced, committed["script_stage_owner_tasks"] - gathered,
                                     committed["script_run_attempts"] - before["script_run_attempts"],
                                     committed["script_group_occ_retries"] -
                                     before["script_group_occ_retries"]))
        thread.join(20)
        after = stats(admin)
        retry_delta = after["script_group_occ_retries"] - before["script_group_occ_retries"]
        dispatch = [delta(after, before, "script_readonly_hint_uses"),
                    delta(after, before, "script_claim_first_starts")]
        final = admin.cmd("MGET", *keys)
        live = settle(admin)
        directed_ok = (not thread.is_alive() and not directed_errors and observed == [1] and
                       final == [b"2"] * len(keys) and live == 0 and dispatch == [1, 1])
        if not directed_ok:
            directed_errors.append("observed=%r final=%r live=%r hinted/claim-first=%r" % (
                observed, final, live, dispatch))
    except Exception as exc:
        directed_errors.append(str(exc))
    finally:
        admin.cmd("DEBUG", "SCRIPT-STAGE-DEFER", "0")
        if thread is not None:
            thread.join(20)
        if thread is None or not thread.is_alive():
            runner.close()
        rival.close()
    note("contention detector forced at least one OCC restart", directed_ok and retry_delta >= 1,
         "retries=+%d hinted/claim-first=%r errors=%r" % (retry_delta, dispatch, directed_errors))

    # Scheduling is unconstrained here. This loop proves liveness and exact increments only;
    # the directed schedule above owns the non-vacuous existence proof of an OCC restart.
    admin.cmd("DEL", *keys)
    admin.cmd("MSET", *sum(([key, "0"] for key in keys), []))
    errors = []
    successes = [0, 0]
    refusals = [dict(TRYAGAIN=0, BUSY=0) for _ in successes]

    def worker(slot, ordered):
        client = Resp()
        try:
            while successes[slot] < 40:
                reply = client.cmd("EVAL", source, str(len(ordered)), *ordered)
                if reply == 1:
                    successes[slot] += 1
                else:
                    errors.append((slot, reply))
                    return
        finally:
            client.close()

    threads = [threading.Thread(target=worker, args=(0, keys)),
               threading.Thread(target=worker, args=(1, list(reversed(keys))))]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(20)
    alive = [thread.name for thread in threads if thread.is_alive()]
    values = admin.cmd("MGET", *keys)
    note("opposite-order overlapping scripts terminate without deadlock",
         not alive and not errors and successes == [40, 40] and
         values == [b"80"] * len(keys),
         "success=%r alive=%r errors=%r values=%r refusals=%r" %
         (successes, alive, errors[:2], values, refusals))

    # The plain multi-key writer is deliberately a second connection. While script intents are
    # live its fragments must be promoted into one atomic group even on an --atomic=0 boot; the
    # final generation can be either writer's, but never a mix.
    script_writer = Resp()
    mset_writer = Resp()
    race_errors = []
    race_refusals = dict(TRYAGAIN=0, BUSY=0)
    script_source = "for i=1,#KEYS do redis.call('SET',KEYS[i],ARGV[1]) end return 1"

    def script_racer():
        for _ in range(80):
            while True:
                reply = script_writer.cmd("EVAL", script_source, str(len(keys)), *keys, "S")
                if reply == 1:
                    break
                race_errors.append(("script", reply))
                return

    def mset_racer():
        command = [item for key in keys for item in (key, "M")]
        for _ in range(80):
            reply = mset_writer.cmd("MSET", *command)
            if reply != b"OK":
                race_errors.append(("mset", reply))
                return

    racers = [threading.Thread(target=script_racer), threading.Thread(target=mset_racer)]
    for thread in racers:
        thread.start()
    for thread in racers:
        thread.join(20)
    race_alive = [thread.name for thread in racers if thread.is_alive()]
    raced_values = admin.cmd("MGET", *keys)
    note("cross script and plain MSET serialize without a torn generation",
         not race_alive and not race_errors and
         raced_values in ([b"S"] * len(keys), [b"M"] * len(keys)),
         "alive=%r errors=%r values=%r refusals=%r" %
         (race_alive, race_errors[:2], raced_values, race_refusals))
    script_writer.close()
    mset_writer.close()
    admin.close()


def maxmemory_pressure():
    client = Resp()
    try:
        distinct, _ = geometry(client)
        keys = distinct[:2]
        client.cmd("CONFIG", "SET", "maxmemory", "0")
        client.cmd("CONFIG", "SET", "maxmemory-policy", "noeviction")
        client.cmd("FLUSHALL")

        before_control = stats(client)
        control = client.cmd(
            "EVAL", "redis.call('SET',KEYS[1],'control-a'); "
                    "redis.call('SET',KEYS[2],'control-b'); return 1",
            "2", *keys)
        after_control = stats(client)
        note("maxmemory negative control commits below pressure",
             control == 1 and client.cmd("MGET", *keys) == [b"control-a", b"control-b"] and
             after_control.get("script_group_commits", 0) ==
             before_control.get("script_group_commits", 0) + 1,
             "reply=%r commits=+%d" % (
                 control, after_control.get("script_group_commits", 0) -
                 before_control.get("script_group_commits", 0)))

        client.cmd("MSET", keys[0], "old-a", keys[1], "old-b")
        client.cmd("CONFIG", "SET", "maxmemory", "1048576")
        filler = b"F" * 4096
        oom = None
        filled = 0
        target_owner = client.cmd("DEBUG", "SHARD", keys[0])
        for index in range(20000):
            filler_key = "xscript:oom:%d" % index
            if client.cmd("DEBUG", "SHARD", filler_key) != target_owner:
                continue
            reply = client.cmd("SET", filler_key, filler)
            if isinstance(reply, RespError):
                oom = reply
                break
            filled += 1
        note("noeviction pressure detector reaches exact OOM",
             isinstance(oom, RespError) and
             oom.message == "OOM command not allowed when used memory > 'maxmemory'." and
             filled > 0, "owner=%r filled=%d reply=%r" % (target_owner, filled, oom))

        # Redis 7.4 decides OOM once, at script start (script.c scriptVerifyOOM), and never
        # stops a script after its first write. The filler's inserts cannot cross the slice,
        # so KEYS[1]'s owner is full but not over it: the script starts, and its APPLY may
        # overshoot the limit like Redis's script does.
        def attempt(source, value):
            before = stats(client)
            reply = client.cmd("EVAL", source, "2", *keys, value)
            values = client.cmd("MGET", *keys)
            after = stats(client)
            aborts = after.get("script_group_aborts_oom", 0) - before.get("script_group_aborts_oom", 0)
            return reply, values, aborts, "reply=%r value_lengths=%r aborts=+%d" % (
                reply, [len(v) if isinstance(v, bytes) else None for v in values], aborts)

        both = "redis.call('SET',KEYS[1],ARGV[1]); redis.call('SET',KEYS[2],ARGV[1]); return 1"
        reply, values, aborts, detail = attempt(both, b"Y" * 8192)
        note("cross script admitted at start completes past maxmemory (no APPLY OOM abort)",
             reply == 1 and values == [b"Y" * 8192] * 2 and aborts == 0, detail)
        # Now KEYS[1]'s owner is over its slice at start: the first DENYOOM write is refused
        # inside the script, before any effect, with Redis's script error frame.
        client.cmd("CONFIG", "SET", "maxmemory", "1")
        reply, values, aborts, detail = attempt(both, b"W" * 8192)
        note("cross script over maxmemory at start refuses its first DENYOOM write",
             isinstance(reply, RespError) and reply.message.startswith(
                 "OOM command not allowed when used memory > 'maxmemory'. script: ") and
             values == [b"Y" * 8192] * 2 and aborts == 0, detail)
        # A non-DENYOOM first write marks the script dirty; every later write proceeds.
        reply, values, aborts, detail = attempt(
            "redis.call('DEL',KEYS[2]); " + both, b"Z" * 8192)
        note("cross script over maxmemory keeps writing after a non-DENYOOM first write",
             reply == 1 and values == [b"Z" * 8192] * 2 and aborts == 0, detail)
    finally:
        client.cmd("CONFIG", "SET", "maxmemory", "0")
        client.cmd("FLUSHALL")
        client.close()


def staging_limit_control():
    client = Resp()
    try:
        distinct, _ = geometry(client)
        keys = distinct[:2]
        client.cmd("DEL", *keys)
        before = stats(client)
        small = client.cmd("EVAL", "return #KEYS", "2", *keys)
        if client.cmd("CONFIG", "GET", "maxmemory") != [b"maxmemory", b"0"]:
            raise AssertionError("staging control needs the default maxmemory=0 boot")
        size = 2 * 1024 * 1024 + 1  # two staged values exceed the automatic 4 MiB budget
        client.cmd("MSET", keys[0], "A" * size, keys[1], "B" * size)
        refused = client.cmd(
            "EVAL", "redis.call('SET',KEYS[1],'changed'); return 1", "2", *keys)
        values = client.cmd("MGET", *keys)
        after = stats(client)
        note("staging budget negative control succeeds below the cap", small == 2, repr(small))
        note("staging budget fires before RUN and preserves values",
             isinstance(refused, RespError) and
             refused.message == "ERR cross-shard script staging limit exceeded" and
             values == [b"A" * size, b"B" * size] and
             after.get("script_group_aborts_oom", 0) ==
             before.get("script_group_aborts_oom", 0) + 1,
             "reply=%r aborts=+%d" %
             (refused, after.get("script_group_aborts_oom", 0) -
              before.get("script_group_aborts_oom", 0)))
    finally:
        client.close()


if MODE not in ("stage0", "all", "limit", "reserve", "window"):
    raise SystemExit("unknown xscript battery mode %r" % MODE)

if MODE != "reserve":
    watch_declared_keys_only()
if MODE == "all":
    reservation_counterexample()
    reservation_release_paths()
    core_semantics()
    contention_and_deadlock()
    maxmemory_pressure()
elif MODE == "reserve":
    reservation_counterexample()
    reservation_release_paths()
elif MODE == "limit":
    staging_limit_control()
elif MODE == "window":
    cut_window_fifo()
if FAIL:
    raise SystemExit("%d xscript checks failed" % FAIL)
print("XSCRIPT %s directed battery passed" % MODE, flush=True)
