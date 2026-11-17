#!/usr/bin/env python3
"""XS-NOTIFY-1: a cross-owner script that writes its two declared keys must publish keyspace
events and CLIENT TRACKING invalidations, like a single-owner script and like Redis.

Per attempt and per shape (cross-owner pair, same-shard pair, same-owner/two-shard pair):
  T (RESP3, CLIENT TRACKING ON) reads both keys (enrols them);
  S (RESP2) is PSUBSCRIBEd to __keyspace@0__:* and __keyevent@0__:*;
  W runs EVAL "set KEYS[1]; set KEYS[2]" 2 k1 k2 v.
Collected for up to 1 s: invalidations on T, events on S.
A HIT for the cross-owner shape = DEBUG SHARDS shows different owners before AND after the
attempt and script_crossshard_activations advanced by exactly one.
"""
import argparse
import functools
import json
import os
import sys
import time


from srv import Server, shards_of, geometry_text  # noqa: E402
from resp import info_dict, b2s, Push  # noqa: E402

SCRIPT = "redis.call('set', KEYS[1], ARGV[1]); redis.call('set', KEYS[2], ARGV[1]); return 1"

# 1.1 (claim11b): a writing multi-shard script claims its keys first and is never escalated. The
# optimistic READ window and its escalation exist only for a call dispatched from a warm read-only
# hint (decision b): the escalated phase seeds that hint on W with the non-writing call
# (ARGV[2] == 'r', no effects, no events) before every forced attempt, and requires the writing
# call to have used it (script_readonly_hint_uses +1). The same writes, the same expected events.
HINTED = ("if ARGV[2] == 'w' then redis.call('set', KEYS[1], ARGV[1]); "
          "redis.call('set', KEYS[2], ARGV[1]) end return 1")
# The claim-first window (decision a, TomoKV forced runs only): W's script is held claimed and run
# but not applied (DEBUG SCRIPT-APPLY-DEFER) when a rival SET of KEYS[1] arrives; the rival waits on
# the claim (atomic_txn_writer_marks). Redis runs the two in arrival order, so the expected stream
# is the script's four events then the rival's two, T is invalidated for both keys, and the final
# pair is [rival, value]. Recorded as extra '<shape>_claimed' rows, checked like every shape.
# TomoKV promises each command's events in its own order, not a global cross-client order
# (`git show ba4d702dec4bd889b27beadc034c4c8b3fa25054:MEASURE-REQUEST-notifyorder.md`: "No global cross-client order ... is claimed"): the rival's two
# events may interleave with the script's on the shared keyevent channel. "ordered events" here is
# therefore: exactly those six frames, the script's four in program order and the rival's two in
# order; whether the stream also equals Redis's interleaving is recorded (redis_order), not asserted.
CLAIM_HOLD_US = 300000


def interleaving(events, first, second):
    """True when `events` is exactly an interleaving of the in-order sequences first + second."""
    @functools.lru_cache(maxsize=None)
    def fits(i, j):
        if i + j == len(events):
            return i == len(first) and j == len(second)
        frame = events[i + j]
        return ((i < len(first) and first[i] == frame and fits(i + 1, j)) or
                (j < len(second) and second[j] == frame and fits(i, j + 1)))
    return len(events) == len(first) + len(second) and fits(0, 0)


def pick_keys(c, is_redis):
    if is_redis:
        return {"cross_owner": ("xs:a", "xs:b"), "same_shard": ("ss:a", "ss:b"),
                "same_owner_2shards": ("so:a", "so:b")}
    names = ["k%d" % i for i in range(4096)]
    geo = []
    for i in range(0, len(names), 256):
        geo += shards_of(c, names[i:i + 256])
    m = dict(zip(names, geo))
    cross = same_shard = same_owner = None
    for a in names:
        for b in names[:400]:
            if a == b:
                continue
            (sa, oa), (sb, ob) = m[a], m[b]
            if cross is None and oa != ob:
                cross = (a, b)
            if same_shard is None and sa == sb:
                same_shard = (a, b)
            if same_owner is None and oa == ob and sa != sb:
                same_owner = (a, b)
        if cross and same_shard and same_owner:
            break
    out = {"cross_owner": cross, "same_shard": same_shard}
    if same_owner:
        out["same_owner_2shards"] = same_owner
    return out


def stat(c, field):
    return int(info_dict(c).get(field, "0"))


def collect(sub, trk, want_ev, want_keys, seconds=1.0):
    """Keyspace events (in arrival order) and invalidation pushes, until everything expected
    arrived or `seconds` passed."""
    deadline = time.monotonic() + seconds
    events, invals = [], []
    while time.monotonic() < deadline:
        for f in sub.poll_pushes(0.02):
            f = b2s(f)
            if isinstance(f, list) and f and f[0] == "pmessage":
                events.append((f[2], f[3]))
        for f in trk.poll_pushes(0.0):
            if isinstance(f, Push):
                f = b2s(f)
                if f[0] == "invalidate":
                    invals.append(f[1])
        flat = {x for iv in invals if iv for x in iv}
        if want_ev <= set(events) and want_keys <= flat:
            break
    return events, invals


def claimed_attempt(admin, w, rival, trk, sub, k1, k2, val):
    w.call("SET", k1, "init"); w.call("SET", k2, "init")
    trk.call("GET", k1); trk.call("GET", k2)
    time.sleep(0.02)
    trk.poll_pushes(0.05); sub.poll_pushes(0.05)
    trk.pushes.clear()
    names = ("script_run_attempts", "script_claim_first_starts", "script_claim_first_commits",
             "atomic_txn_writer_marks")
    before = {n: stat(admin, n) for n in names}
    held = False
    assert admin.call("DEBUG", "SCRIPT-APPLY-DEFER", CLAIM_HOLD_US) == "OK"
    try:
        w.send("EVAL", SCRIPT, 2, k1, k2, val)
        deadline = time.monotonic() + 1.0
        while time.monotonic() < deadline and not held:
            now = {n: stat(admin, n) for n in names}
            held = (now["script_run_attempts"] > before["script_run_attempts"] and
                    now["script_claim_first_starts"] > before["script_claim_first_starts"] and
                    now["script_claim_first_commits"] == before["script_claim_first_commits"] and
                    stat(admin, "atomic_txn_intents_live") > 0)
            if not held:
                time.sleep(0.001)
    finally:
        assert admin.call("DEBUG", "SCRIPT-APPLY-DEFER", 0) == "OK"  # later activations only
    rival.send("SET", k1, "rival")
    met = False
    deadline = time.monotonic() + CLAIM_HOLD_US / 2e6
    while time.monotonic() < deadline and not met:
        met = stat(admin, "atomic_txn_writer_marks") > before["atomic_txn_writer_marks"]
        if not met:
            time.sleep(0.001)
    still_open = stat(admin, "script_claim_first_commits") == before["script_claim_first_commits"]
    r = w.read()
    rr = rival.read()
    script_events = [("__keyspace@0__:%s" % k1, "set"), ("__keyevent@0__:set", k1),
                     ("__keyspace@0__:%s" % k2, "set"), ("__keyevent@0__:set", k2)]
    rival_events = [("__keyspace@0__:%s" % k1, "set"), ("__keyevent@0__:set", k1)]
    expected = script_events + rival_events  # Redis: the script, then the rival
    events, invals = collect(sub, trk, set(expected), {k1, k2})
    # collect() stops once every distinct frame arrived; the rival's frames repeat the script's
    # KEYS[1] frames, so wait (bounded) for the full count before judging the stream.
    deadline = time.monotonic() + 1.0
    while len(events) < len(expected) and time.monotonic() < deadline:
        more, more_invals = collect(sub, trk, set(), set(), 0.05)
        events += more
        invals += more_invals
    got = b2s(w.call("MGET", k1, k2))
    assert r == 1 and rr == "OK" and got == ["rival", val], ("claimed window replies", r, rr, got)
    flat = {x for iv in invals if iv for x in iv}
    ordered = interleaving(tuple(events), tuple(script_events), tuple(rival_events))
    detail = {"held": held, "rival_met_claims": met, "window_open": still_open,
              "events": events, "invalidations": invals, "redis_order": events == expected,
              "counters": {n: stat(admin, n) - before[n] for n in names}}
    return held and met and still_open, ordered, {k1, k2} <= flat, detail


def run(geom, port, attempts, out, force=False):
    is_redis = geom == "redis"
    srv = Server(geom, port, tag="t1")
    srv.start()
    res = {"item": "XS-NOTIFY-1", "geometry": geom, "geometry_text": geometry_text(geom),
           "argv": " ".join(a if a else "''" for a in srv.argv), "shapes": {}}
    try:
        admin = srv.conn(name="admin")
        if force and not is_redis:
            assert admin.call('DEBUG', 'SCRIPT-ESCALATE-FORCE', 1) == 'OK'
        assert admin.call("CONFIG", "SET", "notify-keyspace-events", "KEA") == "OK"
        res["notify_config"] = b2s(admin.call("CONFIG", "GET", "notify-keyspace-events"))
        shapes = pick_keys(admin, is_redis)
        res["keys"] = shapes
        if not is_redis:
            res["keys_geometry_at_start"] = {s: shards_of(admin, list(k)) for s, k in shapes.items()}
        sub = srv.conn(name="sub")
        sub.send("PSUBSCRIBE", "__keyspace@0__:*", "__keyevent@0__:*")
        sub.read(); sub.read()
        trk = srv.conn(name="trk")
        h = trk.call("HELLO", "3")
        assert isinstance(h, dict), h
        assert trk.call("CLIENT", "TRACKING", "ON") == "OK"
        w = srv.conn(name="writer")
        for shape, (k1, k2) in shapes.items():
            st = {"attempts": 0, "hits": 0, "events_ok": 0, "events_missing": 0,
                  "inval_ok": 0, "inval_missing": 0, "not_hit": 0, "examples": []}
            for i in range(attempts):
                st["attempts"] += 1
                w.call("SET", k1, "init"); w.call("SET", k2, "init")
                forced = force and not is_redis and shape != 'same_shard'
                if forced:
                    # Seed W's read-only hint for HINTED (claims, writes nothing, no events).
                    assert w.call("EVAL", HINTED, "2", k1, k2, "seed", "r") == 1
                # enrol both keys for T
                v1 = trk.call("GET", k1); v2 = trk.call("GET", k2)
                time.sleep(0.02)
                # drain any stale frames
                trk.poll_pushes(0.05); sub.poll_pushes(0.05)
                trk.pushes.clear()
                before_geo = None if is_redis else shards_of(admin, [k1, k2])
                act0 = 0 if is_redis else stat(admin, "script_crossshard_activations")
                esc0 = 0 if is_redis else stat(admin, 'script_escalations')
                val = "v%d" % i
                if forced:
                    # FORCE escalates a real conflict; it does not create one.
                    # Pin the lead READ and change that key while the other
                    # shard is parked, including two shards on the same owner.
                    stage0 = stat(admin, 'script_stage_owner_tasks')
                    run0 = stat(admin, 'script_run_attempts')
                    hint0 = stat(admin, 'script_readonly_hint_uses')
                    assert admin.call('DEBUG', 'SCRIPT-STAGE-DEFER', 1000000) == 'OK'
                    w.send('EVAL', HINTED, 2, k1, k2, val, 'w')
                    deadline = time.monotonic() + 0.5
                    while stat(admin, 'script_stage_owner_tasks') == stage0 and time.monotonic() < deadline:
                        time.sleep(0.001)
                    window = (stat(admin, 'script_stage_owner_tasks') - stage0,
                              stat(admin, 'script_readonly_hint_uses') - hint0)
                    assert window == (1, 1), ('lead READ window did not open (stage tasks, hint uses)',
                                              window)
                    assert stat(admin, 'script_run_attempts') == run0, 'window already closed'
                    assert admin.call('SET', k1, 'rival') == 'OK'
                    # Consume the rival's actual events/invalidation before
                    # enrolling again. A failed attempt must publish nothing.
                    rival_events, rival_keys = [], set()
                    deadline = time.monotonic() + 0.25
                    while time.monotonic() < deadline:
                        for f in sub.poll_pushes(0.005):
                            f = b2s(f)
                            if isinstance(f, list) and f and f[0] == 'pmessage':
                                rival_events.append((f[2], f[3]))
                        for f in trk.poll_pushes(0.005):
                            if isinstance(f, Push):
                                f = b2s(f)
                                if f[0] == 'invalidate': rival_keys.update(f[1] or [])
                        if len(rival_events) == 2 and k1 in rival_keys: break
                    assert rival_events == [('__keyspace@0__:' + k1, 'set'), ('__keyevent@0__:set', k1)], rival_events
                    assert k1 in rival_keys, rival_keys
                    assert b2s(trk.call('GET', k1)) == 'rival'
                    trk.pushes.clear()
                    assert stat(admin, 'script_run_attempts') == run0, 'rival missed held READ window'
                    assert admin.call('DEBUG', 'SCRIPT-STAGE-DEFER', 0) == 'OK'
                    r = w.read()
                else:
                    r = w.call("EVAL", SCRIPT, "2", k1, k2, val)
                # collect up to 1 s, stop early once everything expected arrived
                deadline = time.monotonic() + 1.0
                events = []
                invals = []
                while time.monotonic() < deadline:
                    for f in sub.poll_pushes(0.02):
                        f = b2s(f)
                        if isinstance(f, list) and f and f[0] == "pmessage":
                            events.append((f[2], f[3]))
                    for f in trk.poll_pushes(0.0):
                        if isinstance(f, Push):
                            f = b2s(f)
                            if f[0] == "invalidate":
                                invals.append(f[1])
                    have_ev = {(c, m) for c, m in events}
                    want_ev = {("__keyspace@0__:%s" % k1, "set"), ("__keyspace@0__:%s" % k2, "set"),
                               ("__keyevent@0__:set", k1), ("__keyevent@0__:set", k2)}
                    flat = {x for iv in invals if iv for x in iv}
                    if want_ev <= have_ev and {k1, k2} <= flat:
                        break
                after_geo = None if is_redis else shards_of(admin, [k1, k2])
                act1 = 0 if is_redis else stat(admin, "script_crossshard_activations")
                esc1 = 0 if is_redis else stat(admin, 'script_escalations')
                got = w.call("MGET", k1, k2)
                assert r == 1 and b2s(got) == [val, val], (r, got)
                if is_redis:
                    hit = True
                elif shape == "cross_owner":
                    hit = (before_geo[0][1] != before_geo[1][1] and
                           after_geo[0][1] != after_geo[1][1] and act1 - act0 == 1)
                elif shape == "same_shard":
                    hit = before_geo[0][0] == before_geo[1][0] and after_geo[0][0] == after_geo[1][0]
                else:
                    hit = (before_geo[0][1] == before_geo[1][1] and before_geo[0][0] != before_geo[1][0]
                           and after_geo[0][1] == after_geo[1][1])
                if force and shape != 'same_shard' and not is_redis:
                    hit = hit and esc1 > esc0
                have_ev = {(c, m) for c, m in events}
                flat = {x for iv in invals if iv for x in iv}
                want_ev = {("__keyspace@0__:%s" % k1, "set"), ("__keyspace@0__:%s" % k2, "set"),
                           ("__keyevent@0__:set", k1), ("__keyevent@0__:set", k2)}
                ev_ok = events == [("__keyspace@0__:%s" % k1, "set"),
                                   ("__keyevent@0__:set", k1),
                                   ("__keyspace@0__:%s" % k2, "set"),
                                   ("__keyevent@0__:set", k2)]
                inv_ok = {k1, k2} <= flat
                if not hit:
                    st["not_hit"] += 1
                    continue
                st["hits"] += 1
                st["events_ok" if ev_ok else "events_missing"] += 1
                st["inval_ok" if inv_ok else "inval_missing"] += 1
                if len(st["examples"]) < 3 and (not ev_ok or not inv_ok or i == 0):
                    st["examples"].append({"attempt": i, "events": events, "invalidations": invals,
                                           "geo_before": before_geo, "geo_after": after_geo,
                                           "crossshard_activations_delta": act1 - act0,
                                           "escalations_delta": esc1 - esc0})
            res["shapes"][shape] = st
        if force and not is_redis:
            rival = srv.conn(name="rival")
            for shape in ("cross_owner", "same_owner_2shards"):
                if shape not in shapes:
                    continue
                k1, k2 = shapes[shape]
                st = {"attempts": 0, "hits": 0, "events_ok": 0, "events_missing": 0,
                      "inval_ok": 0, "inval_missing": 0, "not_hit": 0, "examples": []}
                for i in range(attempts):
                    st["attempts"] += 1
                    armed, ev_ok, inv_ok, detail = claimed_attempt(admin, w, rival, trk, sub,
                                                                   k1, k2, "c%d" % i)
                    if len(st["examples"]) < 3 and (not armed or not ev_ok or not inv_ok or i == 0):
                        st["examples"].append(dict(detail, attempt=i))
                    if not armed:
                        st["not_hit"] += 1
                        continue
                    st["hits"] += 1
                    st["events_ok" if ev_ok else "events_missing"] += 1
                    st["inval_ok" if inv_ok else "inval_missing"] += 1
                res["shapes"][shape + "_claimed"] = st
            rival.close()
        res["info_tail"] = {} if is_redis else {
            k: v for k, v in info_dict(admin).items()
            if k.startswith("script_") or k.startswith("notify_") or "tracking" in k}
        for c in (sub, trk, w, admin):
            c.close()
    finally:
        srv.stop()
    with open(out, "a") as f:
        f.write(json.dumps(res) + "\n")
    brief = {s: {k: v for k, v in st.items() if k != "examples"} for s, st in res["shapes"].items()}
    print(geom, 'escalated' if force else 'staged', json.dumps(brief), flush=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--geom", required=True)
    ap.add_argument("--port", type=int, default=21051)
    ap.add_argument("--attempts", type=int, default=50)
    ap.add_argument("--out", default="t1.jsonl")
    a = ap.parse_args()
    run(a.geom, a.port, a.attempts, a.out)
