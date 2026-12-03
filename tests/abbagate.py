#!/usr/bin/env python3
"""Same-session headline ABBA gate. No historical rate is a performance target.

WHY NOT STORED REFERENCE NUMBERS. A stored rate goes stale the moment the kernel, compiler,
microcode or machine changes; this tree's old tests/gate_refs.txt was pinned to a kernel that no
longer runs, and the gate's own comments then called every verdict provisional. Measuring both arms
in ONE session on ONE box removes drift, thermal state and machine configuration as variables. The
only difference left between the arms is the code.

THE REFERENCE is the caller's --reference-binary, whose digest is recorded and matched against a
last-push manifest pin when available. Without that argument, origin/cpp is resolved to a full
commit id, then matched against /home/user/Projects/bench-bins/MANIFEST.md. A filename containing
"headline" is NOT evidence of identity; two different digests for one commit are ambiguous and skip.
Missing or unbuildable reference => loud SKIP, never a pass: a correctness-only run must not be able
to call itself a clean gate.

ABBA, NOT A-THEN-B. Every cell runs reference, candidate, candidate, reference and takes the paired
difference. Non-interleaved A/B has produced wrong verdicts on this box before, and a 20-second
window exposes drift that a 90-second window hides. ABBA cancels a LINEAR trend when the run
midpoints are evenly spaced; it cannot promise cancellation of arbitrary interference, periodic
noise or nonlinear drift, so both arm spreads are always reported and a quiet box still matters.

THE THRESHOLD IS DERIVED, NOT CHOSEN. T for a block IS that block's observed reference spread
(100*|A2-A1|/Abar). There is no 3% default, no fixed noise floor, no multiplier, no historical
calibration, and no candidate-dependent widening. A quiet box therefore produces a STRICTER gate,
which is the correct incentive. Two samples measure an observed span, not a confidence interval:
the gate detects losses larger than that span, and a loss inside it is below the session's own
demonstrated resolution -- say that, do not pretend to more.

THE 2% INSTABILITY BOUNDARY IS A VALIDITY CHECK, NOT A REGRESSION ALLOWANCE. An arm whose spread
exceeds 2% fails the MEASUREMENT. Without this, a wildly noisy reference manufactures a permissive
threshold and waves a real regression through. A failed block is never rerun until it happens to
pass, and the best of several runs is never selected.

SATURATION IS A PRECONDITION, not a nice-to-have: an unsaturated cell has headroom that absorbs a
regression, so it cannot detect one at any repetition count. Pinned load levels run one ABBA block
and must still satisfy the productive-role occupancy floor. Unpinned cells, or --escalate,
search until EACH arm stops gaining AND its productive bottleneck role meets the floor.
Raw legacy all-thread busy is retained but cannot penalize legitimate idle executors.
Depth 1 and p99.9 tails are exempt from the occupancy floor and plateau;
raw saturation, workload, timing and completion evidence remain mandatory. Process CPU is NOT substituted for busy
percentage: doing so hides exactly the unsaturated case this check exists to catch.

THE VERDICT NAMES THE WORST CELL. It is the conjunction of cell verdicts; no average across GET,
SET, thread modes or cells can hide the one cell that fails. A failed precondition outranks passing
cells. --only is a diagnostic selection and yields PARTIAL with exit 3, never a complete-tier pass.

Exit 0: every cell passed; 1: failure; 3: loud skip or successful partial diagnostic.
Comparison PASS additionally requires a recent matching standing null. Missing/invalid controls
leave successful measurements PARTIAL and untrusted. --collect-null 1 freezes identical arms and
collects its own null verdict without a prior control; its outer PARTIAL/3 cannot gate a push.
--self-test is serverless. All other runs own and reap only their subprocess PIDs.
"""
import argparse
from contextlib import nullcontext
from dataclasses import asdict, dataclass, replace
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import shlex
import signal
import socket
import subprocess
import sys
import tarfile
import tempfile
import threading
import time

from _lib import Conn, RespError
from gateplan import validate_axes, read_topology, permitted_cpus, default_physical
from gate_measurements import (load as load_measurements, ratio as measured_ratio,
                               apply_floor, configured_reference, instrument_digest)
from gate_quiet import QuietMonitor, QuietViolation
from abba_saturation import (RUN_SATURATION_MARGIN, saturation_exempt,
                             parse_snapshot, productive_saturation, bottleneck_saturation,
                            replay_saturation, require_saturation_window, SATURATION_FLOOR,
                            self_test as saturation_self_test)
from gate_receipt import harness_fingerprint, read_json
from abba_evidence import match_null, null_result
from abba_instrument import instrument_fingerprint
from abba_binaries import stage as stage_binaries, space_check, executable as require_binary
from abba_workloads import (retired_reorder, workload_arguments, prepare_long_keys, merged_tail,
                            require_workload_witness, workload_command_names,
                            memtier_workload_counts, require_workload_accounting)

ROOT = Path(__file__).resolve().parents[1]
WINDOW = 20
WARMUP = 3
TAIL = 5
KEYS = 2_000_000
MIN_BUSY = 98.0        # the busy level we PREFER, and still record; no longer a hard gate
BUSY_FLOOR = SATURATION_FLOOR  # productive-role occupancy; plateau remains independently required
# Run-to-run scatter of one binary's own rate and occupancy on identical bytes, measured by the
# standing nulls (0.71%; 0.6-1.0% across 15 cells). Used to decide when two saturated rungs are the
# same plateau, and how far a single occupancy sample may sit under the floor before the block is
# judged unsaturated. Lives here because load_calibration imports this module.
PLATEAU_TOLERANCE_PCT = 1.0
# Read-local cells above depth 1 run at this box's highest throughput (54-56 Mops/s on GET p32) and
# repeat far less tightly than the rest: measured on IDENTICAL bytes, h11 4.56%, h31 4.62%,
# h27 5.44%, h15 6.51%, against 0.08-1.8% for every non-read-local cell in the same run. Their
# threshold floors here so the tier stops reporting its own scatter as a regression. The cost is
# stated plainly: a real read-local regression smaller than this is not detectable by this cell,
# and needs the multi-instance variance explained rather than a tighter number.
READ_LOCAL_THRESHOLD_FLOOR_PCT = 5.0


#
# SATURATION IS ESTABLISHED BY A RATE PLATEAU, NOT BY A BUSY PERCENTAGE ALONE (owner ruling
# 2026-09-10). Demanding >=98% busy in every run fails a candidate FOR BEING FASTER: a quicker
# server does the same offered work with less CPU, so on 2026-09-10 the h12 SET cell sat at 97.1%
# busy while delivering 24.6 Mops/s against the reference's 22.2 at 98.4% -- an 11% gain the gate
# refused to certify. Adding 50% more load generator threads did not move it; the server simply
# could not be pinned at 98% by any load this box can offer.
#
# Escalation judges the lowest TESTED saturated rung whose two arms stop gaining beyond
# their own measured repeatability under a stable, higher-worker-capacity probe. A stable
# decline may confirm the earlier saturated rung but is explicitly labeled congestion:
# h12 peaked at 26.6 Mops/s with 2 instances and decayed to 24.6 by 16. Neither that decline
# nor a worker-count increase proves unused generator headroom. Never pad a pin into it.
# Load-generator escalation ladder. 8 was not enough: on 2026-09-10 the h12 SET cell left the
# CANDIDATE arm at 97.1% busy while the reference sat at 98.4%, because the candidate was 10.7%
# faster and therefore did the same offered work with less CPU. A faster server needs MORE load to
# saturate, so capping the ladder at 8 makes an improvement fail the saturation precondition -- the
# gate would reject exactly the changes it exists to certify. The preferred diagnostic
# level remains 98%; the enforced BUSY_FLOOR above is unchanged.
# At 512 connections on the default 192 load CPUs, n=12 assigns 16 workers per
# process and two or three clients per worker: all 192 workers serve exactly 512
# connections. n=8 uses 128 workers; n=16 also uses only 128 because its equal
# connection shares must divide the worker count. Keep n=16 as a separate probe,
# but selection must not credit its smaller worker pool as increased capacity.
LADDER = (1, 2, 4, 8, 12, 16)
AVAILABLE_LADDER = (*LADDER, 24)  # Explicit opt-in; the default ceiling remains 16.
# Project measurement-integrity boundary, NOT the regression tolerance.
MAX_SPREAD = 2.0
ORDER = ("A", "B", "B", "A")
PIN_NULL_BLOCKS = 2  # Fixed before sampling: one lucky null cannot certify a rung.
PIN_METHOD = "independent-ceiling-nulls-v1"


class Skip(RuntimeError):
    pass


@dataclass(frozen=True)
class Cell:
    id: str
    mode: str
    read_local: int
    overlap: int
    reorder: int
    op: str
    depth: int
    conns: int
    instances: int = 0     # PINNED load-generator instance count; 0 = unpinned, search for it
    atomic: int = 1
    score: str = "auto"
    mix: str = "-"         # READ:WRITE for MIX/MIX8; short:long for REORDER
    smoke: bool = False
    pin_required: bool = False
    data_bytes: int = 64
    ceiling_status: str = ""  # Fixed-load identical-arm control; never a saturated peak.
    server_flags: str = ""  # Optional srv= argv, shared by BOTH arms; never passed to a shell.
    dbs: int = 0            # 0: existing db0 workload; N: logical connection i selects i % N.
    poll: str = ""          # Optional bare INFO once per second on a dedicated connection.
    keys: int = 0           # 0: existing KEYS; otherwise TOTAL resident keys across databases.
    client_flags: str = ""  # Optional cli= argv for timed memtier load, identical in BOTH arms.

    def __post_init__(self):
        if self.client_flags:
            client_arguments(self.client_flags)
            if self.op not in ("SET", "MIX") or self.dbs:
                raise ValueError("cli=--expiry-range requires a db0 SET or MIX cell")
        # The tail instrument needs 16 independent generators to avoid arrival bursts.
        # This is workload geometry, independent of throughput saturation calibration.
        if self.op == "REORDER" and self.instances == 0:
            object.__setattr__(self, "instances", 16)

    @property
    def metric(self):
        return ("latency_ms" if self.depth == 1 else "rate") if self.score == "auto" else {
            "rate": "rate", "latency": "latency_ms", "p999": "p999_ms"}[self.score]

    @property
    def key_count(self):
        return self.keys or KEYS

    def database_keys(self, database=0):
        count = self.dbs or 1
        return (self.key_count + count - 1 - database) // count


def cell_receipt(cell):
    """Keep every pre-cli cell's serialized parameters byte-for-byte compatible."""
    result = asdict(cell)
    if not cell.client_flags:
        del result["client_flags"]
    return result


def client_arguments(flags):
    # Explicit allowlist: getopt abbreviations, short aliases, unknown options and
    # harness-owned connection/workload/output flags must fail before boot. Like
    # srv=, preserve the supplied argv without a shell or option normalization.
    argv = shlex.split(flags)
    if not flags:
        return argv
    if any(ord(char) < 32 for char in flags):
        raise ValueError("cli= cannot contain control characters")
    if len(argv) == 1 and argv[0].startswith("--expiry-range="):
        value = argv[0].split("=", 1)[1]
    elif len(argv) == 2 and argv[0] == "--expiry-range":
        value = argv[1]
    else:
        raise ValueError("cli= accepts only one exact --expiry-range=MIN-MAX option")
    match = re.fullmatch(r"([1-9][0-9]*)-([1-9][0-9]*)", value)
    if not match or not 1 <= int(match[1]) <= int(match[2]) <= 2147483647:
        raise ValueError("cli=--expiry-range requires positive MIN <= MAX <= 2147483647 seconds")
    return argv


def expiry_witness(cell, before, after, arm):
    """Replay the central INFO STATS endpoints, never warmup or drain counts."""
    if not cell.client_flags:
        return None
    values = []
    for label, snapshot in (("before", before), ("after", after)):
        value = snapshot.get("expired_keys") if isinstance(snapshot, dict) else None
        if not isinstance(value, str) or not re.fullmatch(r"[0-9]+", value):
            raise RuntimeError(f"EXPIRY-FIRED: arm {arm} missing/invalid {label} expired_keys")
        values.append(int(value))
    delta = values[1] - values[0]
    if delta <= 0:
        reason = "no expirations in measured window" if delta == 0 else "expiration counter reset"
        raise RuntimeError(f"EXPIRY-FIRED: arm {arm} expired_keys delta={delta}: {reason}")
    return dict(name="EXPIRY-FIRED", field="expired_keys", before=values[0], after=values[1],
                delta=delta, verdict="PASS")


def server_arguments(flags):
    argv = shlex.split(flags)
    managed = {"port", "bind", "atomic", "enable-debug-command", "save", "appendonly", "dir",
               "ratio", "flip-auto", "shards", "thread-mode", "read-local", "overlap", "reorder",
               "x-overlap", "x-ex-sched", "help", "version", "daemonize"}
    if argv and not argv[0].startswith("--"):
        raise ValueError("srv= must contain server options")
    if any(arg.split("=", 1)[0] in {"--" + name for name in managed} for arg in argv):
        raise ValueError("srv= cannot override harness-owned boot/geometry/workload flags")
    return argv


def server_databases(argv):
    configured = []
    for index, arg in enumerate(argv):
        if arg == "--databases":
            configured.append(argv[index + 1] if index + 1 < len(argv) else "")
        elif arg.startswith("--databases="):
            configured.append(arg.split("=", 1)[1])
    if len(configured) > 1 or any(not re.fullmatch(r"[1-9][0-9]*", value) for value in configured):
        raise ValueError("srv= requires one positive --databases value")
    return int(configured[0]) if configured else 0


def cell_options(fields):
    options = {}
    for field in fields:
        name, sep, value = field.partition("=")
        if not sep or name not in ("srv", "dbs", "poll", "keys", "cli") or name in options:
            raise ValueError(f"unknown/duplicate cell option: {field}")
        options[name] = value
    flags = options.get("srv", "")
    argv = server_arguments(flags)
    configured = server_databases(argv)
    dbs = options.get("dbs", "0")
    keys = options.get("keys", "0")
    if not re.fullmatch(r"-1|0|[1-9][0-9]*", dbs) or not re.fullmatch(r"0|[1-9][0-9]*", keys):
        raise ValueError("dbs= requires 0, -1 (auto), or N; keys= requires 0 or N")
    dbs = int(dbs)
    if dbs == -1:
        if not configured:
            raise ValueError("dbs=-1 needs srv=--databases N")
        dbs = configured
    if dbs and dbs > configured:
        raise ValueError("dbs= exceeds the explicit srv=--databases N")
    poll = options.get("poll", "0")
    if poll not in ("0", "info1hz"):
        raise ValueError("poll= requires 0 or info1hz")
    client_flags = options.get("cli", "")
    if "cli" in options and not client_flags.strip():
        raise ValueError("cli= requires a client option")
    client_arguments(client_flags)
    return dict(server_flags=flags, dbs=dbs, poll="" if poll == "0" else poll, keys=int(keys),
                client_flags=client_flags)


def read_cells(path, *, placement=None, measurements=None, instrument_sha256=None):
    cells = []
    measurements = load_measurements() if measurements is None else measurements
    instrument = (instrument_sha256 or instrument_digest() if any(floor["status"] == "calibrated"
                  for floor in measurements["load_floors"].values()) else None)
    for lineno, line in enumerate(path.read_text().splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        fields = [x.strip() for x in line.split("|")]
        if len(fields) != 11 and len(fields) < 15:
            raise ValueError(f"{path}:{lineno}: expected 11 legacy or 15 extended pipe-separated fields plus options")
        ident, mode, rl, ov, ro, op, depth, conns, _measured, _busy, pinned = fields[:11]
        data_bytes = 64
        if ":" in op:
            # Private studies retain the headline's 15 fields. Encoding the size in
            # the operation makes older instruments fail instead of silently using 64 B.
            sized = re.fullmatch(r"(GET|SET|MGET|MSET|MSETNX):([1-9][0-9]*)", op)
            if (not sized or len(fields) < 15 or
                    path.resolve() == (ROOT / "tests/headline_cells.txt").resolve()):
                raise ValueError(f"{path}:{lineno}: OP:BYTES requires a private 15-field cell")
            op, data_bytes = sized[1], int(sized[2])
        if (not re.fullmatch(r"[A-Za-z0-9_-]+", ident) or mode not in ("1s", "2s")
                or op not in ("GET", "SET", "MGET", "MSET", "MSETNX", "MIX", "MIX8", "REORDER")
                or not re.fullmatch(r"p[1-9][0-9]*", depth)
                or not re.fullmatch(r"[1-9][0-9]*", conns)
                or any(not re.fullmatch(prefix + "=[01]", value)
                       for prefix, value in (("rl", rl), ("ov", ov), ("ro", ro)))):
            raise ValueError(f"{path}:{lineno}: unsupported/malformed cell: {line}")
        # Production measurements have one home. The reserved legacy columns remain
        # readable for private diagnostic fixtures, whose pins never modify production.
        if path.resolve() == (ROOT / "tests/headline_cells.txt").resolve() and fields[8:11] != ["-"] * 3:
            raise ValueError(f"{path}:{lineno}: measurements belong in gate_measurements.json")
        extra = {}
        if len(fields) >= 15:
            atomic, score, mix, smoke = fields[11:15]
            if (not re.fullmatch(r"atomic=[01]", atomic)
                    or score not in ("score=rate", "score=latency", "score=p999")
                    or not re.fullmatch(r"mix=(-|[1-9][0-9]*:[1-9][0-9]*)", mix)
                    or not re.fullmatch(r"smoke=[01]", smoke)
                    or not re.fullmatch(r"-|[1-9][0-9]*", pinned)):
                raise ValueError(f"{path}:{lineno}: malformed extended workload fields")
            extra = dict(atomic=int(atomic[-1]), score=score[6:], mix=mix[4:],
                         smoke=smoke[-1] == "1", pin_required=int(depth[1:]) > 1)
            try:
                extra.update(cell_options(fields[15:]))
            except ValueError as error:
                raise ValueError(f"{path}:{lineno}: {error}") from error
        cell = Cell(ident, mode, int(rl[-1]), int(ov[-1]), int(ro[-1]),
                    op, int(depth[1:]), int(conns),
                    int(pinned) if re.fullmatch(r"[1-9][0-9]*", pinned) else 0,
                    data_bytes=data_bytes, **extra)
        if cell.dbs and (cell.dbs > min(cell.conns, cell.key_count) or cell.op == "REORDER"):
            raise ValueError(f"{path}:{lineno}: dbs= needs a key and connection per DB; REORDER is unsupported")
        if cell.keys and cell.op == "REORDER":
            raise ValueError(f"{path}:{lineno}: keys= is unsupported for REORDER")
        if ((cell.op in ("MIX", "MIX8", "REORDER")) != (cell.mix != "-")
                or (cell.op == "REORDER") != (cell.metric == "p999_ms")
                or (cell.depth == 1 and cell.metric == "rate")):
            raise ValueError(f"{path}:{lineno}: workload, mix and scoring disagree")
        if pinned == "-" and cell.op != "REORDER":
            cell = apply_floor(cell, measurements, placement=placement, instrument_sha256=instrument)
        cells.append(cell)
    if not cells or len({c.id for c in cells}) != len(cells):
        raise ValueError("headline cells must be nonempty with unique IDs")
    return cells


def selected_cells(cells, subset, only=""):
    selected = [cell for cell in cells if subset == "full" or cell.smoke]
    if not selected:
        raise ValueError(f"cell source has no {subset} cells")
    if only:
        requested = set(only.split(","))
        if requested - {cell.id for cell in selected}:
            raise ValueError("--only names a cell absent from the selected subset")
        selected = [cell for cell in selected if cell.id in requested]
    return selected


def selected_split_ratio(args, threads):
    measurements = load_measurements()
    if str(threads) not in measurements["geometries"]["abba"]:
        cells = selected_cells(read_cells(args.cells, measurements=measurements), args.subset, args.only)
        if all(cell.mode == "1s" for cell in cells):
            # A fused-only diagnostic has no IO/ex split to invent or calibrate.
            # Preserve the reviewed ratio in existing geometries and still refuse
            # an unknown geometry if even one selected cell actually boots split.
            return "not-applicable (1s only)"
    return measured_ratio("abba", threads, measurements)


def coverage(cells):
    result = {"count": len(cells), "ids": [cell.id for cell in cells],
            "modes": sorted({cell.mode for cell in cells}),
            "operations": sorted({cell.op for cell in cells}),
            "commands": sorted({command for cell in cells for command in workload_command_names(cell)}),
            "depths": sorted({cell.depth for cell in cells}),
            "connections": sorted({cell.conns for cell in cells}),
            "data_bytes": sorted({cell.data_bytes for cell in cells}),
            "atomic": sorted({cell.atomic for cell in cells}),
            "scores": sorted({cell.metric for cell in cells}),
            "pending_pins": [cell.id for cell in cells if not saturation_exempt(cell) and not cell.instances]}
    # Keep the existing --list-cells JSON byte-for-byte unchanged when no option is used.
    for name in ("server_flags", "dbs", "poll", "keys", "client_flags"):
        values = {cell.id: getattr(cell, name) for cell in cells if getattr(cell, name)}
        if values:
            result[name] = values
    return result


def workload_data_bytes(cells):
    sizes = {cell.data_bytes for cell in cells}
    return next(iter(sizes)) if len(sizes) == 1 else {cell.id: cell.data_bytes for cell in cells}


def workload_keys(cells):
    counts = {cell.key_count for cell in cells}
    return next(iter(counts)) if len(counts) == 1 else {cell.id: cell.key_count for cell in cells}


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def capture(argv, cwd=ROOT, timeout=30):
    return subprocess.run([str(a) for a in argv], cwd=cwd, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)


def git(*args):
    p = capture(["git", *args])
    if p.returncode:
        raise RuntimeError(p.stdout.strip())
    return p.stdout.strip()


def cpus(spec):
    if not spec:
        return []
    result = set()
    for part in spec.split(","):
        if not re.fullmatch(r"[0-9]+(-[0-9]+)?", part):
            raise ValueError(f"invalid CPU list: {spec}")
        bounds = [int(x) for x in part.split("-")]
        lo, hi = bounds[0], bounds[-1]
        if hi < lo:
            raise ValueError(f"invalid CPU range: {part}")
        result.update(range(lo, hi + 1))
    return sorted(result)


def cpu_string(values):
    return ",".join(str(c) for c in values)


def check_placement(server_cpus, load_cpus, server_smt=(), load_smt=()):
    validate_axes(server_cpus, server_smt, load_cpus, load_smt)
    if not 2 <= len(server_cpus) <= 32:
        raise ValueError("ABBA requires 2-32 physical server cores; the headline geometry caps at 32")


def resolve_geometry(args):
    """Default to 32 real server cores and lend every other permitted core to load."""
    if all(getattr(args, key) is not None for key in ("server_cores", "load_cores", "load_smt")):
        return
    topology = read_topology()
    available = permitted_cpus(topology)
    physical = default_physical(available, topology)
    server = None if args.server_cores is None else cpus(args.server_cores)
    load = None if args.load_cores is None else cpus(args.load_cores)
    if server is None and load is None:
        if len(physical) <= 32:
            raise ValueError("ABBA default needs 32 physical server cores plus separate load cores; "
                             "supply explicit CPU axes for a smaller diagnostic geometry")
        server, load = physical[:32], physical[32:]
    elif server is None or load is None:
        supplied = load if server is None else server
        occupied = {topology[cpu] for cpu in supplied}
        remaining = [cpu for cpu in physical if topology[cpu] not in occupied]
        if server is None:
            server = remaining[:32]
        else:
            load = remaining
    args.server_cores, args.load_cores = cpu_string(server), cpu_string(load)
    if args.load_smt is None:
        # Omission enables generator headroom; an explicitly empty --load-smt
        # reserves those siblings. Server siblings can never be assigned to load.
        occupied = {topology[cpu] for cpu in server}
        args.load_smt = cpu_string(sorted({sibling for cpu in load for sibling in topology[cpu]
                                           if sibling in available and sibling not in load
                                           and topology[cpu] not in occupied}))


def select_port(ports, port):
    if ports is None:
        first = last = 8700 if port is None else port
    else:
        if not re.fullmatch(r"[0-9]+-[0-9]+", ports):
            raise ValueError("--ports must be first-last")
        first, last = map(int, ports.split("-"))
    if not 1 <= first <= last <= 65535:
        raise ValueError("--ports must be an ascending range within 1-65535")
    chosen = first if port is None else port
    if not first <= chosen <= last:
        raise ValueError(f"--port {chosen} lies outside --ports {first}-{last}")
    return chosen, (first, last)


def load_layout(load_cpus, n, conns, dbs=0):
    """Keep the cell's TOTAL connections fixed; partition physical/SMT pairs together."""
    if dbs:
        return multidb_layout(load_cpus, n, conns, dbs)
    if not 1 <= n <= conns:
        raise ValueError("every load instance needs at least one connection")
    groups, seen = [], set()
    for cpu in load_cpus:
        if cpu in seen:
            continue
        topology = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list")
        siblings = set(cpus(topology.read_text().strip())) if topology.exists() else {cpu}
        group = sorted(siblings.intersection(load_cpus))
        groups.append(group)
        seen.update(group)
    if n > len(groups):
        raise ValueError("more load instances than physical CPU groups")
    assignments = []
    for i in range(n):
        assigned = sorted(c for g in groups[i * len(groups) // n:(i + 1) * len(groups) // n]
                          for c in g)
        assignments.append(assigned)
    # Existing cells include pin=3 with 512 TOTAL connections. Rounding that to 510
    # changes the workload; skipping it never runs the row. Preserve the existing
    # equal layouts when divisible. Otherwise distribute whole clients per thread:
    # 16 threads x (10,11,11) clients preserves 512 and the generator's thread count.
    # Splitting 170/171/171 would force only 10/9/9 threads under memtier's -t/-c grammar.
    common_threads = max(t for t in range(1, min(16, min(map(len, assignments)), conns // n) + 1)
                         if conns % t == 0)
    client_units = conns // common_threads
    result = []
    for i, assigned in enumerate(assignments):
        if conns % n:
            clients = (i + 1) * client_units // n - i * client_units // n
            result.append({"cpus": assigned, "threads": common_threads, "clients": clients})
            continue
        per_instance = conns // n
        threads = max(t for t in range(1, min(16, len(assigned), per_instance) + 1)
                      if per_instance % t == 0)
        result.append({"cpus": assigned, "threads": threads, "clients": per_instance // threads})
    return result


def multidb_layout(load_cpus, n, conns, dbs):
    """Memtier SELECT is process-wide: subdivide the N CPU groups by database.

    At least one process per database, with max(N, dbs) processes in total.
    Logical connection indices are explicit; their union is exactly range(conns)
    and every index selects index % dbs. Small CPU budgets must share CPU groups.
    """
    if not 1 <= dbs <= conns:
        raise ValueError("every database needs at least one connection")
    base = load_layout(load_cpus, n, conns)
    processes = max(n, dbs)
    result = []
    for index in range(processes):
        database, group = index % dbs, index % n
        shares = len(range(database, processes, dbs))
        rank = index // dbs
        first, stride = database + rank * dbs, dbs * shares
        connections = len(range(first, conns, stride))
        if not connections:
            raise ValueError("load plan has an empty database process")
        assigned = base[group]["cpus"]
        groups, seen = [], set()
        for cpu in assigned:
            if cpu in seen:
                continue
            path = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list")
            siblings = set(cpus(path.read_text().strip())) if path.exists() else {cpu}
            pair = sorted(siblings.intersection(assigned))
            groups.append(pair)
            seen.update(pair)
        parts, part = len(range(group, processes, n)), index // n
        selected = groups[part * len(groups) // parts:(part + 1) * len(groups) // parts]
        assigned = sorted(cpu for pair in (selected or [groups[part % len(groups)]]) for cpu in pair)
        threads = max(t for t in range(1, min(16, len(assigned), connections) + 1)
                      if connections % t == 0)
        result.append(dict(cpus=assigned, threads=threads, clients=connections // threads,
                           database=database, connection_start=first, connection_stride=stride))
    return result


def database_counts(conn, cell):
    counts = {}
    try:
        for database in range(cell.dbs):
            if conn.must("SELECT", database) != b"OK":
                raise RuntimeError(f"SELECT {database} failed")
            counts[str(database)] = conn.must("DBSIZE")
    finally:
        conn.must("SELECT", 0)
    expected = {str(database): cell.database_keys(database) for database in range(cell.dbs)}
    if counts != expected:
        raise RuntimeError(f"per-DB population differs: expected {expected}, observed {counts}")
    return counts


class InfoPoller:
    """One persistent bare-INFO client, active from load launch through drain.

    The lock also brackets the harness's central INFO STATS endpoints: no poll
    can straddle an endpoint, so its completed command is subtracted exactly.
    """
    def __init__(self, port):
        self.conn = Conn("127.0.0.1", port, timeout=10)
        self.lock = threading.Lock()
        self.stopping = threading.Event()
        self.record = dict(command="INFO", period_seconds=1, polls=[], error=None,
                           started_monotonic=time.monotonic())
        self.thread = threading.Thread(target=self.run, name="abba-info1hz", daemon=True)
        self.thread.start()

    def run(self):
        target = self.record["started_monotonic"]
        try:
            while not self.stopping.wait(max(0, target - time.monotonic())):
                with self.lock:
                    sent = time.monotonic()
                    if sent - target >= 1:
                        raise RuntimeError("INFO poller missed an entire 1 Hz period")
                    body = self.conn.must("INFO")
                    finished = time.monotonic()
                    if not isinstance(body, bytes) or b"# Keyspace\r\n" not in body:
                        raise RuntimeError("bare INFO poll lacks its keyspace section")
                    self.record["polls"].append(dict(scheduled_monotonic=target,
                        sent_monotonic=sent, finished_monotonic=finished,
                        latency_ms=1000 * (finished - sent), reply_bytes=len(body)))
                target += 1
        except Exception as error:
            self.record["error"] = f"{type(error).__name__}: {error}"

    def count(self):
        # Caller holds lock while reading a central server counter endpoint.
        self.check()
        return len(self.record["polls"])

    def check(self):
        if self.record["error"]:
            raise RuntimeError(self.record["error"])

    def close(self):
        if self.stopping.is_set():
            return
        self.record["stopped_monotonic"] = time.monotonic()
        self.stopping.set()
        self.thread.join(timeout=11)
        if self.thread.is_alive():
            self.record["error"] = "INFO poller did not stop"
        self.conn.close()
        self.record["completed_polls"] = len(self.record["polls"])
        duration = self.record["stopped_monotonic"] - self.record["started_monotonic"]
        if len(self.record["polls"]) < max(1, math.floor(duration)):
            self.record["error"] = self.record["error"] or "INFO poller has incomplete period coverage"


def pre_receipt_databases(explicit, run):
    """Evidence recorded before runs carried a databases receipt, replayed as implicit 1.

    Every current run records the value its server applied: modern arms boot with
    --databases (srv= or the implicit 1) and a pre-knob reference, which may omit the
    flag, records legacy_databases. An implicit cell's run with a recorded server_argv
    and none of the three predates the receipt; its binary ran the then-default single
    database. Explicit srv=--databases cells were always recorded and stay exact.
    """
    argv = run.get("server_argv")
    return (not explicit and "configured_databases" not in run and "legacy_databases" not in run and
            isinstance(argv, list) and bool(argv) and
            not any(str(arg) == "--databases" or str(arg).startswith("--databases=") for arg in argv))


def require_cell_options_evidence(cell, run):
    client_flags = client_arguments(cell.client_flags)
    if client_flags:
        commands, layout = run.get("load_argv", []), run.get("load_layout", [])
        if not layout or len(commands) != len(layout) or any(
                argv[-len(client_flags):] != client_flags or
                any(arg.startswith("--expiry") for arg in argv[:-len(client_flags)])
                for argv in commands):
            raise RuntimeError("client argv did not retain the cell's exact cli= suffix")
        witness = expiry_witness(cell, run.get("info_before"), run.get("info_after"), run.get("arm", "?"))
        if run.get("expiry_witness") != witness:
            raise RuntimeError("EXPIRY-FIRED: recorded witness differs from central INFO STATS endpoints")
    flags = server_arguments(cell.server_flags)
    if flags and run.get("server_argv", [])[-len(flags):] != flags:
        raise RuntimeError("server argv did not retain the cell's srv= flags")
    explicit = server_databases(flags)
    if not pre_receipt_databases(explicit, run) and run.get("configured_databases") != (explicit or 1):
        raise RuntimeError("server did not apply the exact databases value (srv= or implicit 1)")
    if cell.dbs:
        expected = {str(database): cell.database_keys(database) for database in range(cell.dbs)}
        if (not isinstance(run.get("population"), dict) or
                run["population"].get("database_counts") != expected or
                run.get("database_counts_after") != expected or
                run.get("configured_databases", 0) < cell.dbs):
            raise RuntimeError("missing or incorrect multi-DB population/boot evidence")
        layout, commands = run.get("load_layout", []), run.get("load_argv", [])
        if not layout or len(layout) != len(commands):
            raise RuntimeError("missing multi-DB generator argv")
        indices = []
        for placement, argv in zip(layout, commands):
            database = placement["database"]
            assigned = [placement["connection_start"] + i * placement["connection_stride"]
                        for i in range(placement["threads"] * placement["clients"])]
            if ([arg for arg in argv if arg.startswith("--select-db=")] != [f"--select-db={database}"] or
                    [arg for arg in argv if arg.startswith("--key-maximum=")] !=
                    [f"--key-maximum={cell.database_keys(database)}"] or
                    any(i % cell.dbs != database for i in assigned)):
                raise RuntimeError("generator did not SELECT logical connection i % dbs")
            indices.extend(assigned)
        if sorted(indices) != list(range(cell.conns)):
            raise RuntimeError("multi-DB layout changed the total connection inventory")
    if cell.poll:
        record = run.get("info_poller", {})
        polls = record.get("polls", [])
        central = run.get("central_info_polls", {})
        if (record.get("error") or not polls or record.get("completed_polls") != len(polls) or
                not 0 <= central.get("before", -1) <= central.get("after", -1) <= len(polls) or
                central.get("subtracted") != central.get("after", 0) - central.get("before", 0) or
                not math.floor(run["window_seconds"]) <= central.get("subtracted", 0) <= math.ceil(run["window_seconds"])):
            raise RuntimeError("incomplete INFO polling evidence")
        for index, poll in enumerate(polls):
            if (poll["scheduled_monotonic"] != record["started_monotonic"] + index or
                    not 0 <= poll["sent_monotonic"] - poll["scheduled_monotonic"] < 1 or
                    poll["finished_monotonic"] < poll["sent_monotonic"] or poll["reply_bytes"] <= 0):
                raise RuntimeError("INFO polling missed a period or returned invalid timing")
        start = run["midpoint_monotonic"] - run["window_seconds"] / 2
        end = run["midpoint_monotonic"] + run["window_seconds"] / 2
        if (record["started_monotonic"] > start or record.get("stopped_monotonic", 0) < end or
                central["before"] != sum(poll["finished_monotonic"] <= start for poll in polls) or
                central["after"] != sum(poll["finished_monotonic"] <= end for poll in polls)):
            raise RuntimeError("INFO polling endpoints do not bracket the measured window")
        expected_commands = (int(run["info_after"]["total_commands_processed"]) -
                             int(run["info_before"]["total_commands_processed"]) - 1 - central["subtracted"])
        if run["commands"] != expected_commands:
            raise RuntimeError("INFO polling leaked into workload throughput")


def spread(a, b):
    return 200.0 * abs(a - b) / (a + b)


def paired(runs, metric="rate"):
    if len(runs) != 4 or tuple(r["arm"] for r in runs) != ORDER:
        raise ValueError("measurements must be A1, B1, B2, A2 (ABBA)")
    values = [r[metric] for r in runs]
    if any(not math.isfinite(v) or v <= 0 for v in values):
        raise ValueError(f"invalid {metric}: {values}")
    a1, b1, b2, a2 = values
    a, b = (a1 + a2) / 2, (b1 + b2) / 2
    # Adjacent differences, with both pairs oriented candidate minus reference.
    delta = 100 * ((b1 - a1) + (b2 - a2)) / (a1 + a2)
    return {"metric": metric, "reference": [a1, a2], "candidate": [b1, b2],
            "reference_mean": a, "candidate_mean": b, "delta_pct": delta,
            "pair_deltas_pct": [100 * (b1 - a1) / a1, 100 * (b2 - a2) / a2],
            "reference_spread_pct": spread(a1, a2), "candidate_spread_pct": spread(b1, b2),
            "threshold_pct": spread(a1, a2)}


def fastest_mean(round_):
    p = paired(round_["runs"])
    return max(p["reference_mean"], p["candidate_mean"])


def peak_index(rounds):
    """Numerical throughput peak, retained as a diagnostic rather than a load floor."""
    return max(range(len(rounds)), key=lambda i: fastest_mean(rounds[i]))


def saturation_score(run, cell):
    evidence = replay_saturation(run.get("saturation"), floor_pct=BUSY_FLOOR, mode=cell.mode)
    return require_saturation_window(evidence, run)["score_pct"]


# A null run measures resolution and must not be vetoed by the flat rules it is measuring.
NULL_MODE = "null-mode"


def resolution_bounds(control, cell_id):
    """Per-metric floors this cell earned from the standing null, or None without one.

    spread     : the largest spread either arm showed on identical bytes -- the stability bound
                 cannot honestly be tighter than what the same binary repeats to;
    abs_delta  : the largest |paired delta| on identical bytes -- the threshold cannot honestly
                 be tighter than the instrument's own between-arm error.
    Spreads are maxima over every block. Repeats at the same load pool signed
    differences over all reference sums before taking |delta|. Distinct load
    probes remain separate rows and the largest pooled error is inherited.
    """
    if not control:
        return None
    rows = [r for r in (control.get("null_control") or {}).get("resolution") or [] if r.get("cell") == cell_id]
    if not rows:
        return None
    bounds = {}
    for r in rows:
        b = bounds.setdefault(r["metric"], {"spread": 0.0, "abs_delta": 0.0})
        b["spread"] = max(b["spread"], r.get("reference_spread_pct", 0.0), r.get("candidate_spread_pct", 0.0))
        b["abs_delta"] = max(b["abs_delta"], r.get("absolute_delta_pct", 0.0))
        if "status" in r:
            b["status"] = ("UNRESOLVED" if "UNRESOLVED" in (b.get("status"), r["status"])
                           else "RESOLVING")
    return bounds


def spread_limit(metric, bounds):
    if bounds is NULL_MODE:
        return math.inf
    if bounds and metric in bounds:
        return max(MAX_SPREAD, bounds[metric]["spread"])
    return MAX_SPREAD


def load_block_evidence(cell, block, bounds=None):
    """Validate every measured block, including probes not selected for the comparison.

    A noisy probe must not certify a quieter neighbor. Keep its failure even if a later
    rung would have looked better; searching again cannot erase a bad measurement.
    """
    n, runs = block["instances"], block["runs"]
    reasons = []
    rate = paired(runs)
    metrics = [cell.metric]
    if cell.depth > 1:
        metrics.append("rate")  # Escalation's plateau needs stable throughput too.
    if cell.metric == "p999_ms":
        metrics.append("long_p999_ms")
    for metric in dict.fromkeys(metrics):
        values = paired(runs, metric)
        limit = spread_limit(metric, bounds)
        for arm in ("reference", "candidate"):
            if values[f"{arm}_spread_pct"] > limit:
                reasons.append(f"{arm} {metric} spread exceeds the project's {limit:g}% stability boundary")
    if any(run.get("complete") is not True or run.get("error") for run in runs):
        reasons.append("incomplete or failed ABBA measurement")
    if any(run.get("instances") != n for run in runs):
        reasons.append("measurement instance count differs from its block")
    if any(not isinstance(run.get("busy_pct"), (int, float)) or
           not math.isfinite(run["busy_pct"]) or not 0 <= run["busy_pct"] <= 100 for run in runs):
        reasons.append("invalid server busy measurement")
    saturation = []
    for index, run in enumerate(runs, 1):
        if cell.client_flags:
            try:
                require_cell_options_evidence(cell, run)
            except (RuntimeError, ValueError) as error:
                reasons.append(f"run {index}:{run.get('arm', '?')}: {error}")
        try:
            saturation.append(saturation_score(run, cell))
        except (ValueError, TypeError) as error:
            reasons.append(f"run {index}:{run.get('arm', '?')}: {error}")
    layout = runs[0].get("load_layout")
    if not isinstance(layout, list) or len(layout) != max(n, cell.dbs) or any(
            run.get("load_layout") != layout for run in runs):
        reasons.append("missing or inconsistent generator layouts across ABBA arms")
        workers = None
    else:
        workers = 0
        connections = 0
        assigned = []
        for placement in layout:
            threads, clients, cpus_ = (placement.get(key) for key in ("threads", "clients", "cpus"))
            if (type(threads) is not int or type(clients) is not int or
                    threads <= 0 or clients <= 0 or not isinstance(cpus_, list) or
                    not cpus_ or threads > len(cpus_) or
                    any(type(cpu) is not int or cpu < 0 for cpu in cpus_)):
                reasons.append("invalid generator thread/client/CPU layout")
                workers = None
                break
            workers += threads
            connections += threads * clients
            assigned.extend(cpus_)
        if workers is not None:
            if cell.dbs:
                if layout != load_layout(sorted(set(assigned)), n, cell.conns, cell.dbs):
                    reasons.append("generator layout differs from the exact multi-DB plan")
            elif connections != cell.conns or len(assigned) != len(set(assigned)):
                reasons.append("generator layout changes total connections or shares assigned CPUs")
    return {"instances": n, "valid": not reasons, "validation_reasons": reasons,
            "minimum_busy_pct": min(run["busy_pct"] for run in runs),
            "minimum_saturation_pct": min(saturation) if len(saturation) == 4 else None,
            "rate": rate, "worker_threads": workers, "load_layout": layout}


def select_load_floor(cell, rounds, bounds=None):
    """Choose the lowest TESTED stable plateau, with a larger worker-capacity probe.

    Compare each arm with itself at the next rung. Taking max(A,B) before comparing can
    hide one arm still climbing behind the other's different knee. Choosing a numerical
    maximum first also makes the later gain test tautological: its successor cannot win.
    Neither a worker-count increase nor a plateau proves unused generator capacity; that
    remains explicitly unproven until the separate live load controls establish it.
    """
    if any(type(block["instances"]) is not int or block["instances"] <= 0 for block in rounds):
        raise ValueError("invalid load rung")
    if any(a["instances"] >= b["instances"] for a, b in zip(rounds, rounds[1:])):
        raise ValueError("load escalation must use increasing distinct rungs")
    evidence = [load_block_evidence(cell, block, bounds) for block in rounds]
    invalid = [f"measurement n={row['instances']}: {reason}"
               for row in evidence for reason in row["validation_reasons"]]
    numerical_peak = peak_index(rounds)
    pinned = bool(cell.depth > 1 and cell.instances and len(rounds) == 1 and
                  rounds[0]["instances"] == cell.instances)
    if cell.ceiling_status:
        from abba_ceiling import CEILING_STATUSES
        if cell.ceiling_status not in CEILING_STATUSES or not pinned or saturation_exempt(cell):
            invalid.append("invalid ceiling-only load plan")
    selected, confirmation = None, None
    tested = []
    for index, current in enumerate(evidence):
        row = {**current, "rejection_reasons": list(current["validation_reasons"])}
        tested.append(row)
        if saturation_exempt(cell) or pinned:
            if not invalid:
                selected = index
            continue
        if current["minimum_saturation_pct"] is None or current["minimum_saturation_pct"] < BUSY_FLOOR:
            row["rejection_reasons"].append(f"server below the {BUSY_FLOOR:g}% productive-role floor in some ABBA run")
        if index + 1 == len(evidence):
            row["rejection_reasons"].append("no higher-instance confirmation block")
            continue
        above = evidence[index + 1]
        row["confirmation_instances"] = above["instances"]
        row["confirmation_worker_threads"] = above["worker_threads"]
        if not above["valid"]:
            row["rejection_reasons"].append("higher-instance confirmation measurement is invalid")
        if (current["worker_threads"] is None or above["worker_threads"] is None or
                above["worker_threads"] <= current["worker_threads"]):
            row["rejection_reasons"].append("higher instance count did not increase generator worker capacity")
        row["arm_gains_pct"], row["arm_repeatability_pct"], row["arm_shapes"] = {}, {}, {}
        for arm in ("reference", "candidate"):
            gain = 100 * (above["rate"][f"{arm}_mean"] / current["rate"][f"{arm}_mean"] - 1)
            noise = max(current["rate"][f"{arm}_spread_pct"], above["rate"][f"{arm}_spread_pct"])
            row["arm_gains_pct"][arm], row["arm_repeatability_pct"][arm] = gain, noise
            row["arm_shapes"][arm] = ("gaining" if gain > noise else
                                      "congestion" if gain < -noise else "plateau")
            if gain > noise:
                row["rejection_reasons"].append(f"{arm} still gains beyond its measured repeatability")
        # A stable decline can confirm the earlier saturated peak, as before. It proves
        # congestion at the probe, not spare generator capacity or a reason to pad the pin.
        shapes = row["arm_shapes"].values()
        row["confirmation_shape"] = ("gaining" if "gaining" in shapes else
                                      "congestion" if "congestion" in shapes else "plateau")
        if selected is None and not invalid and not row["rejection_reasons"]:
            selected, confirmation = index, index + 1
    chosen = tested[selected] if selected is not None else None
    return {"method": "lowest-tested-confirmed-rung-v1", "measurement_valid": not invalid,
            "measurement_failures": invalid,
            "status": "INVALID" if invalid else "EXEMPT" if saturation_exempt(cell) else
                      "CEILING" if cell.ceiling_status else "PINNED" if pinned else "CONFIRMED" if chosen else "UNPROVEN",
            "selected_index": selected, "confirmation_index": confirmation,
            "lowest_tested_qualifying_instances": chosen["instances"] if chosen and not pinned and cell.depth > 1 else None,
            "confirmation_instances": evidence[confirmation]["instances"] if confirmation is not None else None,
            "numerical_peak_instances": rounds[numerical_peak]["instances"],
            "generator_headroom": "UNPROVEN", "tested_rungs": tested,
            "lower_rung_rejections": [dict(instances=row["instances"], reasons=row["rejection_reasons"])
                                       for row in tested[:selected if selected is not None else len(tested)]]}


def assess(cell, rounds, bounds=None):
    selection = select_load_floor(cell, rounds, bounds)
    selected = selection["selected_index"]
    # An unqualified peak is retained for diagnosis only. Its row stays FAIL and cannot
    # become a pin recommendation, standing null, or trusted performance result.
    current = rounds[selected if selected is not None else peak_index(rounds)]
    rate = paired(current["runs"])
    p = paired(current["runs"], cell.metric)
    reasons = list(selection["measurement_failures"])
    loss = -p["delta_pct"] if cell.metric == "rate" else p["delta_pct"]
    # The threshold can never be tighter than the instrument's own between-arm error, which the
    # standing null measured on identical bytes for this very cell. Without that floor, a
    # reference that happened to repeat to 0.2% failed a candidate for a 0.7% drift the same
    # binary shows against itself.
    threshold = p["threshold_pct"]
    if bounds and bounds is not NULL_MODE and cell.metric in bounds:
        threshold = max(threshold, bounds[cell.metric]["abs_delta"])
    if cell.read_local and cell.depth > 1:
        threshold = max(threshold, READ_LOCAL_THRESHOLD_FLOOR_PCT)
    source = ("reference-spread" if threshold == p["threshold_pct"]
              else "read-local-floor" if threshold == READ_LOCAL_THRESHOLD_FLOOR_PCT else "null-floor")
    p = {**p, "threshold_pct": threshold, "threshold_source": source}
    if bounds is not NULL_MODE and loss > threshold:
        reasons.append("paired regression exceeds measured reference spread")
    long_tail = None
    if cell.metric == "p999_ms":
        long_tail = paired(current["runs"], "long_p999_ms")
        # Same contract as the primary metric: the blocker command's p99.9 threshold is floored by
        # the null's measured error for THIS metric, and a null run never vetoes on it. Missed on the
        # first pass; it failed t02 on identical bytes after the other fourteen cells passed.
        long_threshold = long_tail["threshold_pct"]
        if bounds and bounds is not NULL_MODE and "long_p999_ms" in bounds:
            long_threshold = max(long_threshold, bounds["long_p999_ms"]["abs_delta"])
        long_tail = {**long_tail, "threshold_pct": long_threshold}
        if bounds is not NULL_MODE and long_tail["delta_pct"] > long_threshold:
            reasons.append("long-command p99.9 regression exceeds measured reference spread")
    gain, plateau_noise = None, None
    if not saturation_exempt(cell) and not cell.ceiling_status:
        if selection["status"] == "PINNED":
            occupancy = [saturation_score(run, cell) for run in current["runs"]]
            # Judge the BLOCK's occupancy by its mean, not by its worst single run. min() of four
            # noisy samples is biased low, so a cell whose true occupancy sits near the floor fails
            # about half the time by chance -- t01 (1s + overlap, REORDER p8) measured 95.26, 95.43
            # at calibration and 94.24 / 95.35 / 95.39 / 95.21 at its pinned rung on IDENTICAL bytes:
            # mean 95.05% against a 95% floor, one sample 0.76pp under. That is measurement scatter,
            # not lost saturation, and re-pinning cannot fix it because the cell's occupancy does not
            # rise with load. A genuinely unsaturated rung moves the mean, and a single run far below
            # the floor still fails via the spread guard below.
            mean_occupancy = sum(occupancy) / len(occupancy)
            worst_allowed = BUSY_FLOOR - RUN_SATURATION_MARGIN
            if mean_occupancy < BUSY_FLOOR or min(occupancy) < worst_allowed:
                reasons.append(
                    f"pinned load level {cell.instances} no longer saturates this cell "
                    f"(productive-role occupancy mean {mean_occupancy:.1f}%, worst {min(occupancy):.1f}%, "
                    f"floor {BUSY_FLOOR:g}%); "
                    f"re-pin it with --escalate and import the calibration into gate_measurements.json")
        elif selected is None:
            reasons.append("no lowest tested load rung has valid saturation and higher-capacity plateau confirmation")
            reasons.extend(f"n={row['instances']}: {reason}"
                           for row in selection["lower_rung_rejections"] for reason in row["reasons"])
        else:
            chosen = selection["tested_rungs"][selected]
            # Retain the old display fields for raw consumers; decisions use BOTH arm-specific
            # comparisons above, never the envelope of whichever arm happens to be fastest.
            gain = max(chosen["arm_gains_pct"].values())
            plateau_noise = max(chosen["arm_repeatability_pct"].values())
    scored = [cell.metric] + (["long_p999_ms"] if cell.metric == "p999_ms" else [])
    unresolved = bool(bounds and bounds is not NULL_MODE and any(
        bounds.get(metric, {}).get("status") == "UNRESOLVED" for metric in scored))
    return {**p, "throughput": rate, "long_tail": long_tail, "instances": current["instances"],
            "busy_pct_abba": [r["busy_pct"] for r in current["runs"]],
            "saturation_pct_abba": [saturation_score(run, cell) if not selection["measurement_failures"]
                                    else None for run in current["runs"]],
            "loss_pct": loss, "margin_pct": loss - p["threshold_pct"],
            "fastest_gain_pct": gain, "plateau_noise_pct": plateau_noise,
            "load_selection": selection, "measurement_valid": selection["measurement_valid"],
            "saturation_exempt": saturation_exempt(cell),
            "ceiling_status": cell.ceiling_status,
            "capacity_claim": "ceiling-load-only" if cell.ceiling_status else
                              "exempt" if saturation_exempt(cell) else "saturated-peak",
            "verdict": "FAIL" if reasons else "UNRESOLVED" if unresolved else "PASS", "reasons": reasons}


def saturation_done(cell, rounds, bounds=None):
    selection = select_load_floor(cell, rounds, bounds)
    return selection["measurement_valid"] and selection["status"] in ("EXEMPT", "CONFIRMED")


def pin_digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":"),
                                    allow_nan=False).encode()).hexdigest()


def select_variance_pin(evidence):
    """Replay compact null observations; never trust stored limits or a selected pin.

    Two pilot ABBAs at the ceiling measure THIS cell's achievable noise. Freeze
    separate limits for |paired delta| and within-arm spread before testing any
    candidate rung. The between-arm limit is capped by the existing 2% instrument
    validity boundary; a noisy pilot cannot authorize a 5-8% false code effect.
    The arm-span limit is the pilots' largest observed span (MGET can have a
    4-5% span with a ~1% paired error). Neither is a confidence interval.
    Two NEW ABBAs must both qualify. Never reuse pilots as ceiling validation,
    retry a failed rung, or raise the limits using the trials being judged.
    """
    from gate_measurements import require
    require(isinstance(evidence, dict) and set(evidence) == {
        "schema", "method", "rate_instances", "confirmation_instances", "ladder",
        "binary_sha256", "noise", "trials", "limits", "selected_instances"},
        "invalid variance-pin fields")
    require(evidence["schema"] == 1 and evidence["method"] == PIN_METHOD,
            "unknown variance-pin method/schema")
    ladder = evidence["ladder"]
    require(isinstance(ladder, list) and ladder and
            all(type(n) is int for n in ladder) and ladder == list(AVAILABLE_LADDER[:len(ladder)]),
            "variance pin requires the bounded instance ladder")
    lower, confirmation = evidence["rate_instances"], evidence["confirmation_instances"]
    require(type(lower) is int and lower in ladder and type(confirmation) is int and
            confirmation in ladder and ladder.index(confirmation) == ladder.index(lower) + 1,
            "variance pin lacks its rate-saturation lower bound and confirmation")
    require(isinstance(evidence["binary_sha256"], str) and
            re.fullmatch(r"[0-9a-f]{64}", evidence["binary_sha256"]), "invalid pin binary digest")
    seen = set()

    def summaries(samples, instances):
        require(isinstance(samples, list) and len(samples) == PIN_NULL_BLOCKS,
                "variance pin needs two independent ABBA nulls")
        result = []
        for sample in samples:
            require(isinstance(sample, dict) and set(sample) == {
                "instances", "order", "rates", "busy_pct", "saturation_pct", "report_sha256"},
                "invalid pin null fields")
            require(type(sample["instances"]) is int and sample["instances"] == instances and
                    sample["order"] == list(ORDER), "pin null changed rung or ABBA order")
            digest = sample["report_sha256"]
            require(isinstance(digest, str) and re.fullmatch(r"[0-9a-f]{64}", digest) and digest not in seen,
                    "pin null is missing or reuses a pilot/trial")
            seen.add(digest)
            for name in ("rates", "busy_pct", "saturation_pct"):
                values = sample[name]
                require(isinstance(values, list) and len(values) == len(ORDER) and
                        all(type(v) in (int, float) and math.isfinite(v) and
                            (v > 0 if name == "rates" else 0 <= v <= 100) for v in values),
                        "invalid pin null " + name)
            scores = sample["saturation_pct"]
            require(sum(scores) / len(scores) >= BUSY_FLOOR and
                    min(scores) >= BUSY_FLOOR - RUN_SATURATION_MARGIN,
                    "pin null no longer saturates the cell")
            result.append(paired([dict(arm=arm, rate=rate)
                                  for arm, rate in zip(ORDER, sample["rates"])]))
        return result

    pilots = summaries(evidence["noise"], ladder[-1])
    limits = dict(absolute_delta_pct=min(MAX_SPREAD, max(abs(p["delta_pct"]) for p in pilots)),
                  arm_spread_pct=max(p[f"{arm}_spread_pct"] for p in pilots
                                     for arm in ("reference", "candidate")))
    trials = evidence["trials"]
    candidates = ladder[ladder.index(lower):]
    require(isinstance(trials, list) and len(trials) <= len(candidates), "invalid variance search length")
    selected, tested = None, []
    for trial, n in zip(trials, candidates):
        require(isinstance(trial, dict) and set(trial) == {"instances", "samples"} and
                type(trial["instances"]) is int and trial["instances"] == n and selected is None,
                "variance search skipped/retried a rung or continued after passing")
        values = summaries(trial["samples"], n)
        delta = max(abs(p["delta_pct"]) for p in values)
        span = max(p[f"{arm}_spread_pct"] for p in values for arm in ("reference", "candidate"))
        passed = delta <= limits["absolute_delta_pct"] and span <= limits["arm_spread_pct"]
        tested.append(dict(instances=n, absolute_delta_pct=delta, arm_spread_pct=span, passed=passed))
        if passed:
            selected = n
    return dict(limits=limits, selected_instances=selected, tested_rungs=tested,
                status="PIN" if selected is not None else "EXHAUSTED" if len(trials) == len(candidates) else "SEARCH")


def pin_null_sample(report, cell, instances, calibration, fingerprint):
    """Validate the full live null before compacting it for the ledger."""
    from abba_evidence import validate_measurements, validate_null, instrument
    from gate_measurements import require
    validate_measurements(report, now=time.time(), expected_instrument=fingerprint,
                          expected_cells=[cell_receipt(replace(cell, instances=instances))])
    validate_null(report, now=time.time())
    require(report["window_seconds"] == WINDOW and report.get("escalate") is False and
            report["candidate"]["sha256"] == calibration["candidate"]["sha256"] and
            report["cell_source"] == calibration["cell_source"], "pin null changed binary, window or workload")
    # Calibration is one-arm; all other instrument inputs must match exactly.
    expected = {**calibration["environment"], "population_by_arm": {"A": "wire", "B": "wire"}}
    require(instrument(report["environment"]) == instrument(expected), "pin null changed measurement geometry")
    blocks = report["cells"][0]["rounds"]
    require(len(blocks) == 1 and blocks[0]["instances"] == instances, "pin null searched instead of testing its rung")
    block = load_block_evidence(cell, blocks[0], NULL_MODE)
    require(block["valid"], "invalid pin null: " + "; ".join(block["validation_reasons"]))
    require(all(set(cpu for item in run["load_layout"] for cpu in item["cpus"]) ==
                set(expected["load_cpus"]) for run in blocks[0]["runs"]), "pin null changed generator allocation")
    runs = blocks[0]["runs"]
    return dict(instances=instances, order=list(ORDER), rates=[run["rate"] for run in runs],
                busy_pct=[run["busy_pct"] for run in runs],
                saturation_pct=[saturation_score(run, cell) for run in runs], report_sha256=pin_digest(report))


def variance_pin_evidence(calibration, rate_row, noise_reports, trials, fingerprint):
    from load_calibration import select_calibration_floor
    from gate_measurements import require
    cell = Cell(**rate_row["cell"])
    require(cell.depth > 1 and cell.metric == "rate", "--pin requires deep rate-scored cells")
    selection = select_calibration_floor(replace(cell, instances=0), rate_row["rounds"])
    require(selection["status"] == "PIN", "variance cannot replace rate-saturation evidence")
    ceiling = min(calibration["environment"]["load_instance_ceiling"], cell.conns,
                  len(calibration["environment"]["load_physical"]))
    ladder = [n for n in AVAILABLE_LADDER if n <= ceiling]
    evidence = dict(schema=1, method=PIN_METHOD, rate_instances=selection["lowest_tested_qualifying_instances"],
        confirmation_instances=selection["confirmation_instances"], ladder=ladder,
        binary_sha256=calibration["candidate"]["sha256"], limits=None, selected_instances=None,
        noise=[pin_null_sample(r, cell, ladder[-1], calibration, fingerprint) for r in noise_reports],
        trials=[dict(instances=t["instances"], samples=[
            pin_null_sample(r, cell, t["instances"], calibration, fingerprint) for r in t["reports"]]) for t in trials])
    result = select_variance_pin(evidence)
    evidence.update(limits=result["limits"], selected_instances=result["selected_instances"])
    return evidence


def pin_main(args):
    """Rate search, independent null pilots, bounded validation, then the sole writer."""
    from gate_measurements import require, validate_fast_calibration, write_calibration
    from load_calibration import main as calibration_main
    require(not args.calibrate and not args.escalate and not args.collect_null and not args.list_cells,
            "--pin cannot combine with --calibrate, --escalate, --collect-null or --list-cells")
    inventory = read_cells(args.cells)
    cells = selected_cells(inventory, args.subset, args.only)
    require(all(not saturation_exempt(c) and c.metric == "rate" for c in cells),
            "--pin requires deep rate-scored cells; select them with --only")
    out = (args.output or ROOT / "build" / f"variance-pin-{time.strftime('%Y%m%d-%H%M%S')}-{os.getpid()}").resolve()
    out.mkdir(parents=True, exist_ok=False)
    report = dict(schema=1, run_kind="variance-pin", verdict="FAIL", complete=False,
                  measurement_valid=False, normal_gate_eligible=False, comparison_trusted=False, cells=[])
    path = out / "results.json"

    def publish():
        path.write_text(json.dumps(report, indent=2) + "\n")

    try:
        store, binaries = stage_binaries(args, out, {"A": args.candidate, "B": args.candidate}, report)
        frozen = binaries["B"]
        fingerprint = instrument_fingerprint(ROOT)
        options = {**vars(args), "pin": False, "candidate": frozen, "binary_store": store.root}
        calibration_args = argparse.Namespace(**{**options, "output": out / "rate-search"})
        rc = calibration_main(calibration_args)
        calibration = read_json(calibration_args.output / "results.json")
        report.update(rate_calibration=calibration, instrument_fingerprint=fingerprint)
        publish()
        require(rc == 3, "rate-saturation search failed")
        validate_fast_calibration(calibration, fingerprint)
        for rate_row in calibration["cells"]:
            cell = Cell(**rate_row["cell"])
            row = dict(cell=cell_receipt(cell), noise_reports=[], trials=[])
            report["cells"].append(row)
            ceiling = min(args.max_instances, cell.conns, len(calibration["environment"]["load_physical"]))
            ladder = [n for n in AVAILABLE_LADDER if n <= ceiling]

            def sample(n, phase, reports):
                for repeat in range(PIN_NULL_BLOCKS):
                    null_args = argparse.Namespace(**{**options, "only": cell.id, "collect_null": 1,
                        "output": out / cell.id / f"{phase}-{repeat + 1}"})
                    rc = main(null_args, _pin_instances={cell.id: n})
                    reports.append(read_json(null_args.output / "results.json"))
                    publish()
                    require(rc == 3, f"{cell.id}: null measurement failed at n={n}")

            sample(ladder[-1], "noise", row["noise_reports"])
            evidence = variance_pin_evidence(calibration, rate_row, row["noise_reports"], [], fingerprint)
            for n in ladder[ladder.index(evidence["rate_instances"]):]:
                trial = dict(instances=n, reports=[])
                row["trials"].append(trial)
                sample(n, f"trial-n{n}", trial["reports"])
                row["pin"] = variance_pin_evidence(calibration, rate_row, row["noise_reports"], row["trials"], fingerprint)
                result = select_variance_pin(row["pin"])
                last = result["tested_rungs"][-1]
                print(f"PIN {cell.id} n={n} |delta|={last['absolute_delta_pct']:.3f}% "
                      f"spread={last['arm_spread_pct']:.3f}% limits={result['limits']} "
                      f"{'qualifies' if last['passed'] else 'escalate'}", flush=True)
                publish()
                if result["status"] == "PIN":
                    break
            require(row["pin"]["selected_instances"] is not None,
                    f"{cell.id}: variance ladder exhausted; no load floor written")
        require(instrument_fingerprint(ROOT) == fingerprint, "instrument changed during pin search")
        report.update(verdict="PIN", complete=True)
        publish()
        updated = write_calibration(path, inventory)
        print("PIN written: " + ", ".join(updated) + f"; evidence={path}; no performance verdict", flush=True)
        return 3
    except (Exception, KeyboardInterrupt) as error:
        report.update(verdict="FAIL", complete=False, reason=f"{type(error).__name__}: {error}")
        publish()
        print(f"PIN FAIL: {report['reason']}; evidence={path}", file=sys.stderr, flush=True)
        return 1


def overall(rows):
    failed = [r for r in rows if r["verdict"] not in ("PASS", "UNRESOLVED")]
    unresolved = [r for r in rows if r["verdict"] == "UNRESOLVED"]
    pool = failed or unresolved or rows
    # A precondition/error failure outranks a throughput win elsewhere.
    worst = max(pool, key=lambda r: (not bool(r.get("assessment")),
                                    r.get("assessment", {}).get("margin_pct", 0)))
    return ("FAIL" if failed else "UNRESOLVED" if unresolved else "PASS"), worst["cell"]["id"]


def manifest_reference(directory, commit):
    manifest = directory / "MANIFEST.md"
    if not manifest.is_file():
        return None
    matches = []
    for line in manifest.read_text().splitlines():
        if not line.startswith("|"):
            continue
        hashes = re.findall(r"(?<![0-9a-f])[0-9a-f]{7,40}(?![0-9a-f])", line)
        if not any(commit.startswith(h) for h in hashes):
            continue
        names = re.findall(r"tomokv-[A-Za-z0-9_.-]+", line)
        for name in names:
            binary = directory / name
            if binary.is_file() and os.access(binary, os.X_OK):
                matches.append(binary.resolve())
    matches = sorted(set(matches))
    if len(matches) > 1 and len({sha256(p) for p in matches}) != 1:
        raise Skip(f"ambiguous manifest: multiple different binaries for origin/cpp {commit}")
    return matches[0] if matches else None


class Children:
    def __init__(self):
        self.active = []

    def start(self, argv, log, cwd, *, pass_fds=()):
        with log.open("w") as stream:
            p = subprocess.Popen([str(a) for a in argv], cwd=cwd, stdout=stream,
                                 stderr=subprocess.STDOUT, start_new_session=True, pass_fds=pass_fds)
        self.active.append(p)
        return p

    def stop(self, p):
        if p.poll() is None:
            p.terminate()
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait(timeout=10)
        if p in self.active:
            self.active.remove(p)

    def close(self):
        for p in list(reversed(self.active)):
            self.stop(p)


def stop_build(process):
    if process.poll() is not None:
        return
    # make and its compiler children have a private session. Find that session's members and
    # signal their exact PIDs; command-line matching can match the gate's own invoking shell.
    process.send_signal(signal.SIGSTOP)
    owned = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit() or int(entry.name) in (os.getpid(), os.getppid()):
            continue
        try:
            fields = (entry / "stat").read_text().rsplit(")", 1)[1].split()
            if int(fields[3]) == process.pid and int(entry.name) != process.pid:
                owned.append(int(entry.name))
        except (FileNotFoundError, ProcessLookupError):
            continue
    for pid in owned:
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    process.kill()
    process.wait()


def resolve_reference(args, out):
    if args.reference_binary is not None:
        binary = args.reference_binary.resolve()
        if not binary.is_file() or not os.access(binary, os.X_OK):
            raise Skip(f"reference executable unavailable: {binary}")
        # An explicit path is the caller's identity assertion. Record its digest and any matching
        # pin, without inventing a source commit when the supplied binary has no manifest entry.
        provenance = {"source": "explicit --reference-binary", "path": str(binary),
                      "sha256": sha256(binary), "commit": "caller-supplied, unverified"}
        try:
            commit = git("rev-parse", "--verify", "origin/cpp^{commit}")
            provenance["last_pushed_commit"] = commit
            pinned = manifest_reference(args.bench_bins, commit)
            if pinned and sha256(pinned) == provenance["sha256"]:
                provenance.update(commit=commit, ref="origin/cpp",
                                  manifest=str(args.bench_bins / "MANIFEST.md"))
        except (RuntimeError, Skip):
            pass
        return binary, provenance
    try:
        commit = git("rev-parse", "--verify", "origin/cpp^{commit}")
    except RuntimeError as e:
        raise Skip(f"no origin/cpp reference: {e}") from e
    # The released identity is reviewed with the other measured inputs. A changed
    # filename, byte stream or last-push commit must not silently choose a new arm.
    if args.bench_bins.resolve() == Path("/home/user/Projects/bench-bins"):
        try:
            return configured_reference(commit)
        except ValueError as error:
            raise Skip(str(error)) from error
    binary = manifest_reference(args.bench_bins, commit)
    provenance = {"commit": commit, "ref": "origin/cpp", "manifest": str(args.bench_bins / "MANIFEST.md")}
    if binary:
        provenance.update(source="pinned MANIFEST.md binary", path=str(binary))
    elif args.build_reference:
        src = out / "reference-source"
        src.mkdir()
        archive = out / "reference.tar"
        p = capture(["git", "archive", "--format=tar", "-o", archive, commit])
        if p.returncode:
            raise Skip(f"reference archive unavailable: {p.stdout}")
        with tarfile.open(archive) as tar:
            tar.extractall(src, filter="data")
        build_cpus = sorted(set(cpus(args.server_cores) + cpus(args.server_smt)
                                + cpus(args.load_cores) + cpus(args.load_smt)))
        # The reference Makefile already compiles separate objects in parallel and carries its
        # own per-TU flags. Keep that build grammar, using the supplied budget before measuring.
        argv = ["taskset", "-c", cpu_string(build_cpus), "make", f"-j{len(build_cpus)}"]
        print(f"REFERENCE: no matching pin; building {commit}; log {out / 'reference-build.log'}", flush=True)
        # Compiler descendants are owned by this make invocation and are reaped only on abort.
        with (out / "reference-build.log").open("w") as log:
            p = subprocess.Popen(argv, cwd=src, stdout=log, stderr=subprocess.STDOUT,
                                 start_new_session=True)
            try:
                rc = p.wait(timeout=1800)
            except subprocess.TimeoutExpired as e:
                raise Skip("reference build timed out; see reference-build.log") from e
            finally:
                if p.poll() is None:
                    stop_build(p)
        if rc:
            raise Skip(f"could not build reference {commit}; see reference-build.log")
        binary = src / "build/tomokv"
        provenance.update(source="built origin/cpp", path=str(binary), build_argv=argv,
                          compiler=capture(["g++", "--version"]).stdout.splitlines()[0])
    else:
        raise Skip(f"NO REFERENCE BINARY for origin/cpp {commit}; no matching MANIFEST.md pin; "
                   "enable --build-reference 1 or refresh the pin. This is NOT a pass.")
    provenance["sha256"] = sha256(binary)
    return binary, provenance


def accepted(binary, name, value):
    require_binary(binary)
    p = capture([binary, f"--{name}", str(value), "--help"], timeout=10)
    if p.returncode == 0 and "usage:" in p.stdout:
        return True
    if "unknown argument" in p.stdout and f"--{name}" in p.stdout:
        return False
    raise RuntimeError(f"cannot probe {binary.name} --{name}: {p.stdout[:500]}")


# Historical reorder spelling is still explicitly mapped for a matching reference.
# Overlap is retired: ov=0 remains a recipe assertion, never a server flag.
LEGACY_KNOBS = {"reorder": "x-ex-sched"}


class NotComparable(RuntimeError):
    """An arm cannot realize this cell; no measurement verdict is meaningful."""


class KnobNotAccepted(NotComparable):
    """A required knob is unsupported, including an explicit zero/off value."""


def require_retired_overlap_off(identity, arm):
    # A PRE binary may still echo the retired default. A POST binary omits it.
    # Fail before population if either arm reports the explored schedule enabled.
    for name in ("overlap", "overlap_enabled", "x_overlap"):
        if name in identity and identity[name] != "0":
            raise KnobNotAccepted(
                f"RETIRED_OVERLAP_ENABLED: arm={arm} INFO {name}={identity[name]!r}; ov=0 required")


def knob_plan(cell, support):
    if cell.overlap != 0:
        raise KnobNotAccepted(
            f"RETIRED_KNOB: overlap={cell.overlap} in cell {cell.id}; only ov=0 is comparable")
    wanted = {"thread-mode": cell.mode, "read-local": cell.read_local, "reorder": cell.reorder}
    plans, notes = {}, ["ov=0 asserts the retired default: neither arm receives --overlap; "
                        "each boot must report overlap absent or zero before population"]
    for arm in ("A", "B"):
        plans[arm] = {}
        for name, value in wanted.items():
            if support[arm].get(name, False):
                plans[arm][name] = value
            elif arm == "A" and name in LEGACY_KNOBS and support[arm].get(LEGACY_KNOBS[name]):
                old = LEGACY_KNOBS[name]
                plans[arm][old] = value
                notes.append(f"reference takes --{name} {value} as --{old} {value}; "
                             "effective boot state is checked separately")
            else:
                raise KnobNotAccepted(
                    f"KNOB_NOT_ACCEPTED: arm={arm} --{name} {value} required by cell {cell.id}; "
                    "refusing to omit a requested knob")
        supported = support[arm].get("databases", True)
        database_arguments(cell, arm, supported)
        if not supported:
            notes.append("reference predates --databases: omit unsupported flag; verify CONFIG GET "
                         "absent/1 and SELECT 0 OK / SELECT 1 error before population")
        elif not server_databases(server_arguments(cell.server_flags)):
            notes.append(f"arm {arm} uses --databases 1 for the single-database paper image; "
                         "CONFIG GET verified before population")
    return plans, notes


def database_arguments(cell, arm, supported):
    """Keep the paper image explicit, allowing only pre-knob reference binaries."""
    explicit = server_databases(server_arguments(cell.server_flags))
    if supported:
        return [] if explicit else ["--databases", "1"]
    if arm != "A" or explicit:
        raise KnobNotAccepted(
            f"KNOB_NOT_ACCEPTED: arm={arm} --databases {explicit or 1} required by cell {cell.id}")
    return []


def verify_databases(conn, configured, legacy=False):
    actual = conn.must("CONFIG", "GET", "databases")
    expected = [b"databases", str(configured).encode()]
    if not legacy:
        if actual != expected:
            raise RuntimeError(f"boot did not apply databases={configured}: {actual!r}")
        return
    # A pre-multidb reference has no knob. Do not merely assume its default: prove
    # SELECT 0 works and SELECT 1 fails before population or any measured traffic.
    if configured != 1 or actual not in ([], expected):
        raise RuntimeError(f"legacy reference is not single-database: {actual!r}")
    rejected = conn.cmd("SELECT", 1)
    if not isinstance(rejected, RespError) or conn.must("SELECT", 0) != b"OK":
        raise RuntimeError(f"legacy reference does not restrict SELECT to DB 0: {rejected!r}")


def lb_snapshot(conn, path):
    raw = conn.must("DEBUG", "LBSIGNALS")
    if not isinstance(raw, bytes):
        raise RuntimeError("DEBUG LBSIGNALS returned no telemetry")
    path.write_bytes(raw)
    return parse_snapshot(raw)


def busy_between(start, end):
    if start.keys() != end.keys():
        raise RuntimeError("thread topology changed during measurement")
    busy, idle, per_thread = 0, 0, {}
    for tid in start:
        b, i = end[tid]["busy"] - start[tid]["busy"], end[tid]["idle"] - start[tid]["idle"]
        if b < 0 or i < 0 or b + i <= 0 or start[tid]["role"] != end[tid]["role"]:
            raise RuntimeError("missing, reset, or changed-role busy counters")
        busy += b
        idle += i
        per_thread[tid] = 100 * b / (b + i)
    return 100 * busy / (busy + idle), per_thread


def busy_deltas(start, end):
    busy_between(start, end)  # Keep the same role/topology/reset validation.
    # Raw role-specific counters are diagnostic evidence, not a new saturation
    # rule. Read-local can leave split executors idle; flipctl.cc also documents
    # the historical submit/reap gap, now covered by IO tenure busy_ns. Retain both counters plus the
    # observed snapshot interval so live results can distinguish those cases
    # from insufficient generator capacity before anyone changes the instrument.
    return {tid: {"role": start[tid]["role"],
                  "busy_ns": end[tid]["busy"] - start[tid]["busy"],
                  "idle_ns": end[tid]["idle"] - start[tid]["idle"]} for tid in start}


def info(conn, section):
    raw = conn.must("INFO", section)
    return dict(line.split(":", 1) for line in raw.decode().splitlines() if ":" in line)


def cpu_seconds(pid):
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def generator_cpu_endpoint(process):
    """Read only this owned child's CPU counters, retaining identity and sampling bounds.

    /proc utime+stime includes the whole process, including coordinator threads. It
    is not a worker-only profile and CPU consumption is not proof of useful progress.
    Missing/exited/reused processes cannot contribute invented zero CPU samples.
    """
    if process.poll() is not None:
        raise RuntimeError(f"load generator PID {process.pid} exited before CPU endpoint")
    read_started = time.monotonic()
    try:
        raw = Path(f"/proc/{process.pid}/stat").read_text()
    except OSError as error:
        raise RuntimeError(f"load generator PID {process.pid} CPU endpoint unavailable: {error}") from error
    read_finished = time.monotonic()
    try:
        fields = raw.rsplit(")", 1)[1].split()
        pid = int(raw.split(" (", 1)[0])
        user, system, threads, start = (int(fields[index]) for index in (11, 12, 17, 19))
        ticks = os.sysconf("SC_CLK_TCK")
        if pid != process.pid or min(user, system, start) < 0 or threads <= 0 or ticks <= 0:
            raise ValueError("invalid process identity or counters")
        if fields[0] in ("Z", "X", "x") or process.poll() is not None:
            raise RuntimeError(f"load generator PID {process.pid} exited during CPU endpoint")
    except (IndexError, ValueError) as error:
        raise RuntimeError(f"load generator PID {process.pid} malformed CPU endpoint: {error}") from error
    return dict(pid=pid, start_time_ticks=start, user_ticks=user, system_ticks=system,
                clock_ticks_per_second=ticks, observed_process_threads=threads,
                user_seconds=user / ticks, system_seconds=system / ticks,
                cpu_seconds=(user + system) / ticks, raw_stat=raw,
                read_started_monotonic=read_started, read_finished_monotonic=read_finished)


def generator_cpu_between(before, after, workers, central_start, central_end):
    """Diagnostic percentages use this process's own endpoint interval, never the wider run.

    Samples sit immediately outside the existing central counter window. Retain the
    sampling offsets rather than claiming exact simultaneous endpoints for all PIDs.
    Values are not clamped: coordinator work may put worker-normalized CPU above 100%.
    Neither this value nor a larger worker count certifies generator headroom.
    """
    if any(before[key] != after[key] for key in ("pid", "start_time_ticks", "clock_ticks_per_second")):
        raise RuntimeError("load generator identity or CPU clock changed between endpoints")
    user, system = after["user_ticks"] - before["user_ticks"], after["system_ticks"] - before["system_ticks"]
    if min(user, system) < 0:
        raise RuntimeError("load generator CPU counter reset between endpoints")
    first = (before["read_started_monotonic"] + before["read_finished_monotonic"]) / 2
    last = (after["read_started_monotonic"] + after["read_finished_monotonic"]) / 2
    if (type(workers) is not int or workers <= 0 or last <= first or central_end <= central_start or
            before["read_started_monotonic"] > before["read_finished_monotonic"] or
            after["read_started_monotonic"] > after["read_finished_monotonic"] or
            before["read_finished_monotonic"] > central_start or
            after["read_started_monotonic"] < central_end):
        raise RuntimeError("invalid load generator CPU sampling bounds or worker count")
    ticks, interval = before["clock_ticks_per_second"], last - first
    seconds = (user + system) / ticks
    return dict(status="COMPLETE", user_ticks_delta=user, system_ticks_delta=system,
                user_seconds_delta=user / ticks, system_seconds_delta=system / ticks,
                cpu_seconds_delta=seconds, endpoint_window_seconds=interval,
                cpu_pct_one_core=100 * seconds / interval,
                cpu_pct_per_configured_worker=100 * seconds / (interval * workers),
                before_offset_from_central_start_seconds=first - central_start,
                after_offset_from_central_end_seconds=last - central_end)


def memtier_totals(path, cell, connections):
    data = json.loads(path.read_text())
    totals = data["ALL STATS"]["Totals"]
    rate, latency = float(totals["Ops/sec"]), float(totals["Latency"])
    if not all(math.isfinite(x) and x > 0 for x in (rate, latency)):
        raise RuntimeError(f"invalid memtier totals in {path}")
    if not {"Connection Errors", "Connection Errors/sec"} <= totals.keys():
        raise RuntimeError(f"missing memtier connection-error counters: {path}")
    if any(float(totals.get(field, 0)) != 0 for field in
           ("Errors", "Errors/sec", "Connection Errors", "Connection Errors/sec")):
        raise RuntimeError(f"memtier reported errors: {path}")
    return {"rate": rate, "latency_ms": latency,
            "connection_errors": totals["Connection Errors"],
            "connection_errors_per_second": totals["Connection Errors/sec"],
            **memtier_workload_counts(cell, data, connections)}


def require_unbound_port(port):
    # Correctness closes connections on this same port before ABBA starts. A plain bind
    # rejects their TIME_WAIT sockets even after the listener and every server PID are gone.
    # Match the server's address reuse, but NEVER enable REUSEPORT: this probe must still
    # reject an actual listener, including one which opted into shared-port listeners.
    with socket.socket() as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(("127.0.0.1", port))


class Runner:
    def __init__(self, args, out, binaries, children):
        self.args, self.out, self.binaries, self.children = args, out, binaries, children
        self.server_cpus = sorted(cpus(args.server_cores) + cpus(args.server_smt))
        self.load_cpus = sorted(cpus(args.load_cores) + cpus(args.load_smt))
        self.legacy_reorder_controls = {}
        self.legacy_reorder_failures = {}
        self.campaign_reorder_controls = None
        self.binary_store = None
        self.database_support = {}  # main probes both arms; direct callers require the knob.
        self.binary_cells = set()
        self.profile_factory = None  # Diagnostic opt-in only: no default PMCs or profile objects.
        self.worker_affinity_factory = None
        self.load_startup_seconds = 0  # Diagnostic allowance; normal generator lifetime stays 28s.

    def verify_binary(self, cell, arm):
        if self.binary_store is not None:
            key = cell.id, arm
            if key not in self.binary_cells:
                space_check(self.out, artifacts=0)
            self.binary_store.verify(arm, self.binaries[arm], full=key not in self.binary_cells)
            self.binary_cells.add(key)

    def legacy_reorder_control(self, cell, arm, knobs):
        if cell.op != 'REORDER' or arm != 'A' or 'x-ex-sched' not in knobs:
            return None
        # Only the known legacy grammar may use this missing-counter fallback.
        # Adding telemetry to an old binary would change
        # the performance reference; instead observe actual dispatch/execution inversions on its
        # unchanged bytes, with FIFO as the negative control. This precedes population/timing.
        # LB is off in the witness to rule out producer/owner changes; measured cells retain their
        # original LB settings. This proves engagement in the directed control, not in the scored
        # interval, whose GET/BITCOUNT progress and long-service-cost checks remain mandatory.
        return self.execution_order_control(cell, arm, read_local=0)

    def read_local_reorder_control(self, cell, arm, knobs):
        if (cell.op != 'REORDER' or cell.mode != '1s' or not cell.read_local or
                not cell.reorder or 'reorder' not in knobs):
            return None
        if self.campaign_reorder_controls is not None:
            proof = self.campaign_reorder_controls.get(cell.id)
            if not proof or proof['binary_sha256'] != sha256(self.binaries[arm]):
                raise RuntimeError(f'{cell.id}: frozen read-local control missing or measured other bytes')
            return proof
        # Keep the local lane armed in both controls: SETRANGE/INCR prove a real
        # owner execution inversion without relying on a GET entering that queue.
        return self.execution_order_control(cell, arm, read_local=1)

    def execution_order_control(self, cell, arm, *, read_local):
        digest = sha256(self.binaries[arm])
        key = digest, cell.mode, read_local
        if key in self.legacy_reorder_failures:
            raise RuntimeError(self.legacy_reorder_failures[key])
        if key not in self.legacy_reorder_controls:
            from legacy_reorder_witness import run_control
            label = 'read-local' if read_local else 'legacy'
            folder = self.out / f'{label}-reorder-{arm}-{cell.mode}'
            args = argparse.Namespace(server_cores=self.args.server_cores,
                server_smt=self.args.server_smt, port=self.args.port,
                attempts=16, blocker_bytes=16 * 1024 * 1024, blocker_count=4,
                read_local=read_local)
            controls = []
            for reorder in (0, 1):
                self.verify_binary(cell, arm)
                row = run_control(args, self.binaries[arm], folder / f'reorder-{reorder}',
                                  cell.mode, reorder)
                controls.append(row)
                valid = row['verdict'] == 'PASS'
                if read_local:
                    delta = row.get('preparatory_counter_delta')
                    valid &= (row.get('armed_attempts', 0) > 0 and
                              (row.get('inversions', 0) > 0 if reorder else row.get('inversions') == 0) and
                              (type(delta) is int and delta > 0 if reorder else delta in (None, 0)))
                if not valid:
                    reason = (f'{label} {cell.mode} reorder={reorder} control failed: '
                              + row.get('reason', 'no reason'))
                    self.legacy_reorder_failures[key] = reason
                    raise RuntimeError(reason)
            if sha256(self.binaries[arm]) != digest:
                raise RuntimeError('binary changed during engagement controls')
            artifact = folder / 'controls.json'
            artifact.write_text(json.dumps(controls, indent=2) + '\n')
            self.legacy_reorder_controls[key] = dict(verdict='PASS', mode=cell.mode,
                controls=[0, 1], binary_sha256=digest, artifact=str(artifact.resolve()),
                artifact_sha256=sha256(artifact),
                scope='live unscored OFF/ON execution-order control; no scored-window permutation count')
            if read_local:
                self.legacy_reorder_controls[key].update(read_local=1,
                    on_counter_delta=controls[1]['preparatory_counter_delta'])
        return self.legacy_reorder_controls[key]

    def population_environment(self):
        return {"population_by_arm": {"A": "wire", "B": "wire"}}

    def memtier(self, layout, *, cell=None):
        key_count = cell.database_keys(layout.get("database", 0)) if cell is not None else KEYS
        argv = ["taskset", "-c", cpu_string(layout["cpus"]), self.args.memtier,
                "-s", "127.0.0.1", "-p", str(self.args.port), "--protocol=redis",
                "-t", str(layout["threads"]), "-c", str(layout["clients"]),
                "--key-minimum=1", f"--key-maximum={key_count}",
                "-d", str(cell.data_bytes if cell is not None else 64),
                "--distinct-client-seed", "--hide-histogram"]
        if cell is not None and cell.dbs:
            if "database" not in layout:
                raise ValueError("multi-DB generator needs an explicit SELECT assignment")
            argv += [f"--select-db={layout['database']}"]
        # memtier rejects its built-in SET:GET pattern whenever --command is
        # present. Those workloads carry a P pattern on EACH command instead;
        # population and built-in GET/SET/MIX retain the original P:P geometry.
        if cell is None or cell.op in ("GET", "SET", "MIX"):
            argv += ["--key-pattern=P:P"]
        return argv

    def prepare_data(self, cell, arm, folder):
        # Experiment hook, called before boot. Production retains wire population;
        # snapshot experiments can copy their own fixture here without changing it.
        pass

    def populate(self, cell, arm, conn, folder):
        if cell.dbs:
            populations, commands = [], []
            try:
                for database in range(cell.dbs):
                    # One sequential client per DB covers every key, even when
                    # its key count does not divide the usual 64 population clients.
                    placement = dict(cpus=self.load_cpus, threads=1, clients=1, database=database)
                    argv = self.memtier(placement, cell=replace(cell, op="SET", mix="-"))
                    argv += ["--pipeline=32", "--ratio=1:0", "-n", "allkeys"]
                    commands.append(argv)
                    populations.append(self.children.start(argv, folder / f"populate-db{database}.log", folder))
                for process in populations:
                    if process.wait(timeout=180):
                        raise RuntimeError("multi-DB key population failed")
            finally:
                for process in populations:
                    self.children.stop(process)
            counts = database_counts(conn, cell)
            samples = {}
            try:
                for database in range(cell.dbs):
                    conn.must("SELECT", database)
                    samples[str(database)] = [conn.must("STRLEN", f"memtier-{number}")
                        for number in (1, cell.database_keys(database))]
                    if samples[str(database)] != [cell.data_bytes] * 2:
                        raise RuntimeError(f"DB {database} population value size differs: {samples}")
                    if cell.op == "MSETNX" and conn.must("MSETNX", "memtier-1", "unchanged") != 0:
                        raise RuntimeError("populated-key MSETNX control did not reject")
            finally:
                conn.must("SELECT", 0)
            return dict(total_keys=cell.key_count, database_counts=counts, sampled_lengths=samples,
                        argv=commands)
        # Populate with the same bytes as the scored command, using the native SET
        # pattern even when the measurement itself uses arbitrary-command mode.
        population = self.memtier({"cpus": self.load_cpus, "threads": 8, "clients": 8},
                                  cell=replace(cell, op="SET", mix="-"))
        population += ["--pipeline=32", "--ratio=1:0", "-n", "allkeys"]
        pop = self.children.start(population, folder / "populate.log", folder)
        if pop.wait(timeout=180):
            raise RuntimeError("key population failed")
        self.children.stop(pop)
        if conn.must("DBSIZE") != cell.key_count:
            raise RuntimeError(f"population did not create exactly {cell.key_count} keys")
        if cell.op == "REORDER":
            extra = prepare_long_keys(conn)
            if conn.must("DBSIZE") != KEYS + extra["keys"]:
                raise RuntimeError("long-blocker population changed the short-key population")
            return extra
        if cell.data_bytes != 64 or cell.op == "MSETNX":
            sampled = {f"memtier-{number}": conn.must("STRLEN", f"memtier-{number}")
                       for number in (1, cell.key_count)}
            if any(length != cell.data_bytes for length in sampled.values()):
                raise RuntimeError(f"population value size differs from cell: {sampled}")
            extra = dict(data_bytes=cell.data_bytes, sampled_lengths=sampled)
            if cell.op == "MSETNX":
                # Standard wire population fills every generated key. This is an NX
                # rejection/avoided-allocation control, not successful owner allocation.
                pairs = [part for number in range(1, 9)
                         for part in (f"memtier-{number}", b"x" * cell.data_bytes)]
                if conn.must("MSETNX", *pairs) != 0:
                    raise RuntimeError("populated-key MSETNX control did not reject")
                extra.update(msetnx_expected_reply=0, msetnx_population="all keys already exist")
            return extra
        return None

    def measure(self, cell, arm, sequence, instances, knobs, *, _calibration=None, _window=None):
        # Calibration reuses this exact load/counter/accounting path. Only its
        # server lifetime and requested window differ; it cannot publish ABBA evidence.
        if _window is not None and (_calibration is None or _window != 10):
            raise ValueError("short windows require the isolated 10-second calibration session")
        window = WINDOW if _window is None else _window
        reused = bool(_calibration)
        if reused and _calibration["cell"] != cell_receipt(cell):
            raise ValueError("calibration session cannot outlive its cell")
        self.verify_binary(cell, arm)
        profile = None
        worker_affinity = None
        poller = None
        legacy_control = self.legacy_reorder_control(cell, arm, knobs)
        read_local_control = self.read_local_reorder_control(cell, arm, knobs)
        folder = self.out / cell.id / f"n{instances}-{sequence}-{arm}"
        folder.mkdir(parents=True)
        layout = load_layout(self.load_cpus, instances, cell.conns, cell.dbs)
        # Never connect to or terminate an existing listener, even if it speaks TomoKV.
        if not reused:
            require_unbound_port(self.args.port)
        command = ["taskset", "-c", cpu_string(self.server_cpus), self.binaries[arm],
                   "--port", str(self.args.port), "--bind", "127.0.0.1", "--atomic", str(cell.atomic),
                   "--enable-debug-command", "yes", "--save", "", "--appendonly", "no",
                   "--dir", str(folder)]
        # Defaults are made explicit so changes to placement cannot masquerade as code gains.
        ex = 0
        if cell.mode == "2s":
            split_ratio = measured_ratio("abba", len(self.server_cpus))
            ex = int(split_ratio.split(":")[1])
            command += ["--ratio", split_ratio, "--flip-auto", "0"]
        command += ["--shards", str(min(8 * (ex if cell.mode == "2s" else len(self.server_cpus)), 256))]
        for name, value in knobs.items():
            command += [f"--{name}", str(value)]
        extra_arguments = server_arguments(cell.server_flags)
        configured_databases = server_databases(extra_arguments) or 1
        legacy_databases = not self.database_support.get(arm, True)
        command += database_arguments(cell, arm, not legacy_databases) + extra_arguments
        started = time.monotonic()
        srv, conn, generators = None, None, []
        log = folder / "server.log"
        result = {"arm": arm, "instances": instances, "complete": False,
                  "data_bytes": cell.data_bytes,
                  "server_argv": [str(x) for x in command],
                  "load_layout": layout, "artifacts": str(folder.relative_to(self.out))}
        if legacy_databases:
            result["legacy_databases"] = "unsupported flag omitted; CONFIG GET absent/1; SELECT 0 OK, SELECT 1 error"
        if _calibration is not None:
            result.update(calibration_only=True, population_reused=reused)
        print(f"  {cell.id} n={instances} {sequence}:{arm} "
              f"{'reuse populated server' if reused else 'boot/populate'}/{window}s", flush=True)
        try:
            if reused:
                srv, conn = _calibration["srv"], _calibration["conn"]
                if srv.poll() is not None:
                    raise RuntimeError("calibration server exited between load rungs")
                result.update(pid=srv.pid, boot_info=_calibration["boot_info"],
                    server_argv=_calibration["server_argv"], population=_calibration["population"],
                    populate_seconds=0.)
                if configured_databases:
                    result["configured_databases"] = _calibration["configured_databases"]
            else:
                self.prepare_data(cell, arm, folder)
                self.verify_binary(cell, arm)
                if self.binary_store is not None:
                    srv = self.binary_store.start(self.children, command, log, folder, arm)
                    result["executable_launch"] = "verified-open-file-descriptor"
                else:
                    srv = self.children.start(command, log, folder)
                deadline = time.monotonic() + 30
                while True:
                    if srv.poll() is not None:
                        # Also diagnose an unlink between the pre-boot check and
                        # taskset's exec, rather than reporting opaque exit 127.
                        self.verify_binary(cell, arm)
                        raise RuntimeError(f"server exited {srv.returncode}: {log.read_text()[-1000:]}")
                    try:
                        conn = Conn("127.0.0.1", self.args.port, timeout=10)
                        identity = info(conn, "server")
                        if int(identity["process_id"]) != srv.pid:
                            raise RuntimeError("listener PID is not our child")
                        break
                    except (OSError, EOFError):
                        if conn:
                            conn.close()
                            conn = None
                        if time.monotonic() >= deadline:
                            raise RuntimeError("server boot timed out")
                        time.sleep(0.1)
                require_retired_overlap_off(identity, arm)
                result.update(pid=srv.pid, boot_info=identity)
                # CONFIG GET echoes the requested knob even when the old reference
                # cannot arm it (split, or fused overlap on). INFO SERVER read_local
                # has always reported the effective lane. Check both arms before SET
                # population or measured load, including write cells: arming also
                # changes immutable replacement and retirement obligations.
                effective_read_local = identity.get("read_local")
                if effective_read_local not in ("0", "1"):
                    raise RuntimeError(f"{arm} boot lacks valid effective INFO SERVER read_local: "
                                       f"{effective_read_local!r}")
                if int(effective_read_local) != cell.read_local:
                    reason = (f"{arm} boot effective read_local={effective_read_local} does not match "
                              f"cell read-local={cell.read_local}; CONFIG GET alone cannot prove arming")
                    if arm == "A":
                        raise NotComparable(reason)
                    raise RuntimeError(reason)
                for name, value in {"atomic": cell.atomic, **knobs}.items():
                    if name == "reorder" and retired_reorder(identity):
                        value = 0
                    actual = conn.must("CONFIG", "GET", name)
                    if actual != [name.encode(), str(value).encode()]:
                        raise RuntimeError(f"boot did not apply {name}={value}: {actual!r}")
                if configured_databases:
                    verify_databases(conn, configured_databases, legacy_databases)
                    result["configured_databases"] = configured_databases
                result["population"] = self.populate(cell, arm, conn, folder)
                result["populate_seconds"] = time.monotonic() - started
                if _calibration is not None:
                    _calibration.update(srv=srv, conn=conn, cell=cell_receipt(cell), boot_info=identity,
                        server_argv=result["server_argv"], population=result["population"])
                    if configured_databases:
                        _calibration["configured_databases"] = result["configured_databases"]
            # Bracket ALL generators, after wire/snapshot population and any service-
            # cost probes. Only the named workload command counters enter accounting;
            # INFO/DEBUG and client protocol setup never become phantom workload ops.
            result["whole_run_commandstats_before"] = info(conn, "commandstats")
            result["whole_run_clients_before"] = info(conn, "clients")
            if cell.poll:
                poller = InfoPoller(self.args.port)
                result["info_poller"] = poller.record
            load_lifetime = self.load_startup_seconds + WARMUP + window + TAIL
            load_launch = time.monotonic() if self.load_startup_seconds else None
            if self.load_startup_seconds:
                result["load_timing"] = dict(startup_allowance_seconds=self.load_startup_seconds,
                    first_launch_monotonic=load_launch, requested_lifetime_seconds=load_lifetime,
                    fresh_warmup_seconds=WARMUP, central_window_seconds=window, tail_seconds=TAIL)
            for i, placement in enumerate(layout):
                argv = self.memtier(placement, cell=cell) + workload_arguments(cell) + [f"--pipeline={cell.depth}",
                        f"--test-time={load_lifetime}",
                        f"--json-out-file={folder / f'load-{i}.json'}"]
                argv += client_arguments(cell.client_flags)
                generators.append(self.children.start(argv, folder / f"load-{i}.log", folder))
                result.setdefault("load_argv", []).append(argv)
            if self.worker_affinity_factory is not None:
                worker_affinity = self.worker_affinity_factory(folder)
                result["load_worker_affinity"] = worker_affinity.record
                worker_affinity.begin(generators, layout, load_launch, load_lifetime)
            if self.load_startup_seconds:
                if time.monotonic() >= load_launch + self.load_startup_seconds:
                    raise RuntimeError("diagnostic load startup allowance expired before fresh warmup")
                result["load_timing"]["warmup_started_monotonic"] = time.monotonic()
            # The counter window excludes setup/teardown and is the SAME for all LGs.
            time.sleep(WARMUP)
            if worker_affinity is not None:
                worker_affinity.verify("after-fresh-warmup")
            if any(p.poll() is not None for p in generators):
                raise RuntimeError("load generator exited before the measurement window")
            if int(info(conn, "clients")["connected_clients"]) != cell.conns + 1 + bool(poller):
                raise RuntimeError("not all requested load connections are active")
            before_lb = lb_snapshot(conn, folder / "lb-before.txt")
            before_lb_at = time.monotonic()
            if len(before_lb.threads) != len(self.server_cpus):
                raise RuntimeError("server thread count differs from requested CPU geometry")
            roles = {role: sum(row["role"] == role for row in before_lb.threads.values())
                     for role in {row["role"] for row in before_lb.threads.values()}}
            expected_roles = ({"fused": len(self.server_cpus)} if cell.mode == "1s"
                              else {"io": len(self.server_cpus) - ex, "ex": ex})
            if roles != expected_roles:
                raise RuntimeError(f"actual thread roles {roles} differ from {expected_roles}")
            result["thread_roles"] = roles
            before_mode = info(conn, "server") if cell.op == "REORDER" else {}
            before_commands = info(conn, "commandstats")
            result.update(mode_before=before_mode, commandstats_before=before_commands)
            # The added /proc reads lie OUTSIDE the unchanged central stats/timer window.
            # Save each raw endpoint immediately so an exit/reset preserves partial evidence.
            generator_cpu = result["generator_cpu"] = {
                "schema": 1, "decision_input": False, "generator_headroom": "UNPROVEN",
                "scope": "whole-process CPU near central window, normalized by configured workers",
                "status": "INCOMPLETE", "processes": []}
            for index, (process, placement) in enumerate(zip(generators, layout)):
                sample = dict(index=index, pid=process.pid, configured_worker_threads=placement["threads"],
                              assigned_cpus=placement["cpus"], status="INCOMPLETE")
                generator_cpu["processes"].append(sample)
                sample["before"] = generator_cpu_endpoint(process)
            if self.profile_factory is not None:
                profile = self.profile_factory(folder)
                result["cpu_profile"] = profile.record
                profile.begin(srv, generators)
            if worker_affinity is not None:
                worker_affinity.verify("before-central-window")
            with poller.lock if poller else nullcontext():
                before = info(conn, "stats")
                before_cpu, t0 = cpu_seconds(srv.pid), time.monotonic()
                poll_before = poller.count() if poller else 0
            if cell.client_flags:
                result["info_before"] = before
            if self.load_startup_seconds:
                # Use the earliest possible generator expiry. Setup consumes its
                # allowance, never the central window or the reserved tail. Both
                # floating and fixed diagnostics use the same requested lifetime.
                remaining = load_launch + load_lifetime - t0
                result["load_timing"].update(central_start_monotonic=t0,
                    minimum_remaining_lifetime_seconds=remaining)
                if remaining < window + TAIL:
                    raise RuntimeError("insufficient diagnostic load lifetime for full central window and tail")
            time.sleep(window)
            with poller.lock if poller else nullcontext():
                after = info(conn, "stats")
                t1, after_cpu = time.monotonic(), cpu_seconds(srv.pid)
                poll_after = poller.count() if poller else 0
            if cell.client_flags:
                # Retain raw endpoints even when a vacuous TTL window fails.
                result.update(info_after=after, window_seconds=t1 - t0,
                              midpoint_monotonic=(t0 + t1) / 2)
                result["expiry_witness"] = expiry_witness(cell, before, after, arm)
            commands = (int(after["total_commands_processed"]) -
                        int(before["total_commands_processed"]) - 1 - (poll_after - poll_before))
            if poller:
                result["central_info_polls"] = dict(before=poll_before, after=poll_after,
                                                     subtracted=poll_after - poll_before)
                if not math.floor(t1 - t0) <= poll_after - poll_before <= math.ceil(t1 - t0):
                    raise RuntimeError("INFO poller did not cover the whole central window at 1 Hz")
            if profile is not None:
                # The same unmodified central command count/window remains the rate.
                # PMCs encompass it; every wider endpoint offset is retained explicitly.
                profile.finish(t0, t1, commands)
            if worker_affinity is not None:
                worker_affinity.finish()
            generator_cpu.update(central_start_monotonic=t0, central_end_monotonic=t1,
                                 central_window_seconds=t1 - t0)
            for sample, process in zip(generator_cpu["processes"], generators):
                sample["after"] = generator_cpu_endpoint(process)
                sample.update(generator_cpu_between(sample["before"], sample["after"],
                    sample["configured_worker_threads"], t0, t1))
            generator_cpu["status"] = "COMPLETE"
            after_lb = lb_snapshot(conn, folder / "lb-after.txt")
            after_lb_at = time.monotonic()
            after_commands = info(conn, "commandstats")
            after_mode = info(conn, "server") if cell.op == "REORDER" else {}
            result.update(mode_after=after_mode, commandstats_after=after_commands)
            if any(p.poll() is not None for p in generators):
                raise RuntimeError(f"load generator ended inside the {window}-second window")
            if int(info(conn, "clients")["connected_clients"]) != cell.conns + 1 + bool(poller):
                raise RuntimeError("load connections disappeared during measurement")
            if commands <= 0:
                raise RuntimeError("no commands completed")
            misses = int(after["keyspace_misses"]) - int(before["keyspace_misses"])
            if cell.client_flags and misses < 0:
                raise RuntimeError("TTL keyspace_misses counter reset")
            if misses != 0 and not cell.client_flags:
                raise RuntimeError(f"GETs missed prepopulated keys: {misses}")
            busy, per_thread = busy_between(before_lb.threads, after_lb.threads)
            result.update(rate=commands / (t1 - t0), commands=commands, window_seconds=t1 - t0,
                          midpoint_monotonic=(t0 + t1) / 2, busy_pct=busy, thread_busy_pct=per_thread,
                          thread_activity_deltas=busy_deltas(before_lb.threads, after_lb.threads),
                          lb_snapshot_window_seconds=after_lb_at - before_lb_at,
                          # Preserve legacy busy separately: idle executors are correct
                          # under split read-local, and cannot dilute its IO bottleneck.
                          # Raw same-window deltas are replayed before either arm earns
                          # the floor. No process CPU substitution or missing-data fallback.
                          saturation=bottleneck_saturation(before_lb, after_lb, floor_pct=BUSY_FLOOR),
                          diagnostic_saturation=productive_saturation(
                              before_lb, after_lb, floor_pct=BUSY_FLOOR),
                          cpu_pct=100 * (after_cpu - before_cpu) / ((t1 - t0) * len(self.server_cpus)),
                          info_before=before, info_after=after)
            result["central_saturation"] = require_saturation_window(result["saturation"], result)
            result["workload_raw"] = dict(before=before_commands, after=after_commands,
                mode_before=before_mode, mode_after=after_mode, legacy_control=legacy_control,
                read_local_control=read_local_control)
            result["workload_witness"] = require_workload_witness(
                cell, before_commands, after_commands, before_mode, after_mode, legacy_control,
                read_local_control)
            totals = result["memtier"] = []
            for i, p in enumerate(generators):
                if p.wait(timeout=30):
                    raise RuntimeError(f"load generator {i} failed; see {folder}")
            if poller:
                poller.close()
                poller.check()
            # All processes have drained and exited before the second endpoint.
            # Keep the central WINDOW calculation above unchanged: these wider
            # endpoints establish counter integrity, not a second throughput rate.
            result["whole_run_commandstats_after"] = info(conn, "commandstats")
            result["whole_run_clients_after"] = info(conn, "clients")
            if cell.dbs:
                result["database_counts_after"] = database_counts(conn, cell)
            for i, placement in enumerate(layout):
                totals.append(memtier_totals(folder / f"load-{i}.json", cell,
                                            placement["threads"] * placement["clients"]))
            if self.load_startup_seconds:
                # HDR includes setup/warmup/tail. Keep each actual memtier runtime
                # (milliseconds in its JSON schema), not a fictional 20s HDR window.
                from abba_worker_affinity import histogram_runtime
                result["full_histogram_runtime"] = histogram_runtime(folder, len(generators), load_lifetime)
                # Pinning pauses generators before their fresh warmup, but their
                # full-run HDR still includes that pause. These diagnostics cannot
                # justify adopting worker pinning for p1 or scored tail latency.
                result["full_histogram_runtime"].update(includes_startup_sigstop=worker_affinity is not None,
                    latency_scoring_eligible=False,
                    limitation="exclude startup pause from scored latency or pin before traffic before any production adoption")
            result["whole_run_accounting"] = require_workload_accounting(
                cell, result["whole_run_commandstats_before"], result["whole_run_commandstats_after"], totals)
            require_cell_options_evidence(cell, result)
            total_rate = sum(t["rate"] for t in totals)
            self.verify_binary(cell, arm)
            result.update(complete=True, memtier=totals, memtier_rate=total_rate,
                          latency_ms=sum(t["latency_ms"] * t["rate"] for t in totals) / total_rate)
            if cell.metric == "p999_ms":
                result.update(merged_tail([json.loads((folder / f"load-{i}.json").read_text())
                                           for i in range(len(generators))],
                                          count_bounds=[row["outstanding_bound"] for row in totals]))
                # Memtier's HDR spans its entire run. State that separately from the
                # central counter window; startup/warmup/tail samples are not silently
                # represented as a histogram of only WINDOW seconds.
                result["histogram_window_seconds"] = load_lifetime
        except BaseException as e:
            if worker_affinity is not None:
                worker_affinity.fail(e)
            if profile is not None and profile.record.get("status") == "INCOMPLETE":
                profile.fail(e)
            if result.get("generator_cpu", {}).get("status") == "INCOMPLETE":
                result["generator_cpu"].update(status="INVALID", error=f"{type(e).__name__}: {e}")
            result["complete"] = False
            result["error"] = f"{type(e).__name__}: {e}"
            raise
        finally:
            try:
                if profile is not None:
                    profile.close()
            except BaseException as error:
                result.update(complete=False, error=f"profile cleanup: {type(error).__name__}: {error}")
                profile.fail(error)
                raise
            finally:
                # A failed counter/artifact close must never strand owned children.
                if poller is not None:
                    poller.close()
                keep_server = _calibration is not None and result.get("complete") is True
                if conn and not keep_server:
                    conn.close()
                for p in generators:
                    self.children.stop(p)
                if srv and not keep_server:
                    self.children.stop(srv)
                if _calibration is not None and not keep_server:
                    _calibration.clear()
                result["wall_seconds"] = time.monotonic() - started
                (folder / "measurement.json").write_text(json.dumps(result, indent=2) + "\n")
        print(f"    {result['rate']/1e6:.5f}M/s legacy-busy={result['busy_pct']:.3f}% "
              f"productive-role={result['central_saturation']['score_pct']:.3f}% "
              f"CPU={result['cpu_pct']:.3f}% latency={result['latency_ms']:.5f}ms", flush=True)
        return result


def print_cell(row):
    c = row["cell"]
    for note in row.get("notes", []):
        print(f"  {c['id']} COMPATIBILITY: {note}", flush=True)
    if "assessment" not in row:
        print(f"{c['id']} {row['verdict']}: {row['reason']}", flush=True)
        return
    a = row["assessment"]
    units, scale = (("ms (short-command p99.9)", 1) if a["metric"] == "p999_ms" else
                    ("ms (depth-1 latency; saturation exempt)", 1) if c["depth"] == 1 else ("Mops/s", 1e6))
    av, bv = [v / scale for v in a["reference"]], [v / scale for v in a["candidate"]]
    print(f"{c['id']} A={av[0]:.6f},{av[1]:.6f} B={bv[0]:.6f},{bv[1]:.6f} {units} "
          f"paired={a['delta_pct']:+.4f}% spread A/B={a['reference_spread_pct']:.4f}/"
          f"{a['candidate_spread_pct']:.4f}% threshold={a['threshold_pct']:.4f}% "
          f"legacy-busy(ABBA)={','.join(f'{x:.3f}' for x in a['busy_pct_abba'])}% "
          f"productive-role(ABBA)={','.join('?' if x is None else f'{x:.3f}' for x in a['saturation_pct_abba'])}% "
          f"instances={a['instances']} {a['verdict']}", flush=True)
    selection = a["load_selection"]
    if selection["status"] == "CEILING":
        print(f"  {a['ceiling_status']}: fixed ceiling load={a['instances']}; "
              "saturation UNPROVEN; no saturated-peak floor", flush=True)
    elif selection["status"] not in ("PINNED", "EXEMPT"):
        print(f"  load floor={selection['lowest_tested_qualifying_instances']} "
              f"({selection['status']}, lowest TESTED qualifying rung); "
              f"confirmation={selection['confirmation_instances']} "
              f"numerical peak={selection['numerical_peak_instances']}; generator headroom UNPROVEN", flush=True)
        if selection["selected_index"] is not None:
            chosen = selection["tested_rungs"][selection["selected_index"]]
            print(f"  workers {chosen['worker_threads']} -> {chosen['confirmation_worker_threads']}; "
                  f"per-arm gains={chosen['arm_gains_pct']} "
                  f"repeatability={chosen['arm_repeatability_pct']} "
                  f"shape={chosen['confirmation_shape']}", flush=True)
    for reason in a["reasons"]:
        print(f"  FAIL: {reason}", flush=True)


def parse_args():
    from abba_standing_null import default_path
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--self-test", action="store_true")
    p.add_argument("--subset", choices=("smoke", "full"), default="full",
                   help="smoke is the 18-cell iteration design; full is required for push/release")
    p.add_argument("--list-cells", action="store_true", help="print selected coverage as JSON without CPU work")
    p.add_argument("--candidate-binary", "--candidate", dest="candidate", type=Path,
                   default=Path(os.getenv("GATE_ABBA_CANDIDATE", ROOT / "build/tomokv")))
    p.add_argument("--reference-binary", type=Path,
                   default=Path(os.environ["GATE_ABBA_REFERENCE"]) if os.getenv("GATE_ABBA_REFERENCE") else None)
    p.add_argument("--cells", type=Path, default=Path(os.getenv("GATE_ABBA_CELLS", ROOT / "tests" / "headline_cells.txt")))
    p.add_argument("--bench-bins", type=Path, default=Path(os.getenv("GATE_ABBA_BINS", "/home/user/Projects/bench-bins")))
    p.add_argument("--build-reference", type=int, choices=(0, 1), default=int(os.getenv("GATE_ABBA_BUILD_REFERENCE", "1")))
    # The gate supplies its planned highest-budget geometry, capped at 32 physical server cores.
    # Standalone derives the same 32-real-core limit from topology, with all
    # remaining cores and their permitted SMT siblings assigned to generators.
    # Explicit --load-smt '' reserves those siblings; server siblings stay reserved.
    p.add_argument("--server-cores", default=os.getenv("GATE_ABBA_CORES"))
    p.add_argument("--server-smt", default=os.getenv("GATE_ABBA_SERVER_SMT", ""))
    p.add_argument("--load-cores", default=os.getenv("GATE_ABBA_LOAD_CORES"))
    p.add_argument("--load-smt", default=os.getenv("GATE_ABBA_LOAD_SMT"))
    p.add_argument("--ports", default=os.getenv("GATE_ABBA_PORTS"),
                   help="permitted first-last bind range; only its first port is needed")
    p.add_argument("--port", type=int,
                   default=int(os.environ["GATE_ABBA_PORT"]) if os.getenv("GATE_ABBA_PORT") else None,
                   help="optional single port inside --ports; standalone default 8700")
    p.add_argument("--memtier", default=os.getenv("GATE_ABBA_MEMTIER", "memtier_benchmark"))
    p.add_argument("--output", type=Path, default=None)
    p.add_argument("--binary-store", type=Path,
                   help="campaign RUN with frozen binaries.json; phase aliases are hard links only")
    p.add_argument("--collect-null", type=int, choices=(0, 1), default=0,
                   help="1 freezes one executable into identical arms and collects a null; always PARTIAL/exit 3")
    p.add_argument("--null-holdout", type=int, choices=(0, 1), default=0,
                   help="1 checks identical arms against fixed published floors and copies the null's block plan")
    p.add_argument("--null-result", type=Path, default=Path(os.getenv("GATE_ABBA_NULL", os.getenv(
        "GATE_RECEIPT_NULL", default_path(ROOT)))),
                   help="recent matched null required for comparison PASS; missing controls retain untrusted diagnostics")
    p.add_argument("--calibrate", action="store_true",
                   help="one-arm 10s search; PIN/EXEMPT/ceiling evidence only, never a performance verdict")
    p.add_argument("--collect-reorder-controls", action="store_true",
                   help="collect campaign read-local OFF/ON workloads and directed scheduler controls")
    p.add_argument("--reorder-controls", type=Path,
                   help="reuse the immutable pre-campaign read-local control receipt")
    p.add_argument("--pin", action="store_true",
                   help="rate search plus independent paired-null variance search; write validated floors; exit 3 on PIN")
    p.add_argument("--escalate", action="store_true",
                   help="ignore pinned load levels and search the ladder; use this to RE-PIN a cell "
                        "after the gate reports its pinned level no longer saturates")
    p.add_argument("--only", default="", help="comma-separated IDs; partial diagnostic, never a full-tier PASS")
    p.add_argument("--max-instances", type=int, choices=AVAILABLE_LADDER, default=16,
                   help="load-instance ceiling (default 16); 1 cannot prove unpinned deep-pipeline saturation")
    return p.parse_args()


def main(args, *, diagnostic_monitor=None, diagnostic_profile=0,
         diagnostic_pin_load_workers=0, diagnostic_load_startup_seconds=0, _pin_instances=None):
    if getattr(args, "collect_reorder_controls", False):
        from abba_reorder_control import collect
        return collect(args)
    if getattr(args, "pin", False):
        if diagnostic_monitor is not None or diagnostic_profile or diagnostic_pin_load_workers or diagnostic_load_startup_seconds:
            raise ValueError("pin search cannot use diagnostic measurement overrides")
        return pin_main(args)
    if getattr(args, "calibrate", False):
        if diagnostic_monitor is not None or diagnostic_profile or diagnostic_pin_load_workers or diagnostic_load_startup_seconds:
            raise ValueError("calibration cannot use diagnostic measurement overrides")
        from load_calibration import main as calibration_main
        return calibration_main(args)
    if args.list_cells:
        cells = selected_cells(read_cells(args.cells), args.subset, args.only)
        print(json.dumps({"subset": args.subset, **coverage(cells)}, indent=2))
        return 0
    start = time.monotonic()
    out = (args.output or ROOT / "build" / f"abbagate-{time.strftime('%Y%m%d-%H%M%S')}-{os.getpid()}").resolve()
    out.mkdir(parents=True, exist_ok=False)
    report = {"schema": 1, "verdict": "FAIL", "started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
              "window_seconds": WINDOW, "order": list(ORDER), "cells": [], "output": str(out),
              "subset": args.subset, "only": args.only, "escalate": args.escalate,
              "run_kind": "null-control" if args.collect_null else "comparison", "comparison_trusted": False}
    holdout = bool(getattr(args, "null_holdout", 0))
    if holdout:
        if (args.collect_null or args.escalate or args.only or args.subset != "full" or
                diagnostic_monitor is not None or _pin_instances is not None):
            raise ValueError("holdout requires a full frozen identical-binary comparison without diagnostic overrides")
        report["run_kind"] = "null-holdout"
    if diagnostic_monitor is not None:
        # Internal-only background qualification may observe the real measurement loop while
        # auditing an unvalidated quiet-screening rule. It must NEVER transiently publish a
        # consumable null or receipt, even if every raw statistical assessment passes.
        report.update(run_kind="background-qualification", normal_gate_eligible=False,
                      measurement_valid=False)
    if args.collect_null:
        report["null_control"] = {"verdict": "FAIL", "reason": "control has not completed"}
        # The independent --pin workflow already fixes PIN_NULL_BLOCKS per
        # trial. Its internal one-block invocations must keep that contract.
        if not args.escalate and diagnostic_monitor is None and _pin_instances is None:
            from abba_null_sampling import policy
            report["null_sampling_policy"] = policy()
    children = Children()
    quiet = None
    rc = 1
    original_affinity = os.sched_getaffinity(0)

    def invalidate_instrument(reason):
        report.update(verdict="FAIL", reason=reason, measurement_valid=False, comparison_trusted=False)
        for row in report["cells"]:
            row["instrument_valid"] = False
            row["instrument_failure"] = reason

    def interrupted(signum, _frame):
        raise InterruptedError(f"interrupted by signal {signum}")

    old_handlers = {sig: signal.getsignal(sig) for sig in (signal.SIGINT, signal.SIGTERM)}
    for sig in old_handlers:
        signal.signal(sig, interrupted)
    try:
        if diagnostic_profile not in (0, 1) or diagnostic_profile and diagnostic_monitor is None:
            report.update(measurement_valid=False, normal_gate_eligible=False)
            raise ValueError("CPU profiling requires the permanently untrusted diagnostic runner")
        if diagnostic_profile:
            report["cpu_profile_requested"] = True
        if (diagnostic_pin_load_workers not in (0, 1) or diagnostic_load_startup_seconds not in (0, 5) or
                (diagnostic_pin_load_workers or diagnostic_load_startup_seconds) and
                (diagnostic_monitor is None or not args.collect_null) or
                diagnostic_pin_load_workers and diagnostic_load_startup_seconds != 5):
            report.update(measurement_valid=False, normal_gate_eligible=False)
            raise ValueError("worker placement requires diagnostic null arms and explicit 5s startup allowance")
        if diagnostic_load_startup_seconds:
            report.update(pin_load_workers=diagnostic_pin_load_workers,
                          load_startup_seconds=diagnostic_load_startup_seconds)
        quiet_file = os.getenv("GATE_QUIET_FILE")
        if quiet_file:
            quiet_path = Path(quiet_file)
            age = time.time() - quiet_path.stat().st_mtime if quiet_path.exists() else -1
            if age < 60 * float(os.getenv("GATE_QUIET_MINUTES", "3")):
                raise QuietViolation(f"quiet file {quiet_path} is absent or too recent; no CPU work started")
        resolve_geometry(args)
        server_physical, load_physical = cpus(args.server_cores), cpus(args.load_cores)
        server_smt, load_smt = cpus(args.server_smt), cpus(args.load_smt)
        check_placement(server_physical, load_physical, server_smt, load_smt)
        server_cpus, load_cpus = sorted(server_physical + server_smt), sorted(load_physical + load_smt)
        args.port, permitted_ports = select_port(args.ports, args.port)
        # The driver also generates control traffic and collects counters. Keep it on load CPUs
        # even when invoked from a shell that was pinned to a correctness worker's server slot.
        os.sched_setaffinity(0, load_cpus)
        split_ratio = selected_split_ratio(args, len(server_cpus))
        placement = dict(server_physical=server_physical, server_smt=server_smt,
                         load_physical=load_physical, load_smt=load_smt, split_ratio=split_ratio)
        cells = read_cells(args.cells, placement=placement)
        report["measurements"] = load_measurements()
        report["cell_source"] = {"path": str(args.cells.resolve()), "sha256": sha256(args.cells),
                                 "text": args.cells.read_text(), "total_cells": len(cells)}
        cells = selected_cells(cells, args.subset, args.only)
        if _pin_instances is not None:
            # Internal pin probes use fresh same-binary evidence at an exact rung;
            # they cannot alter normal comparisons or borrow a ledger pin.
            if (not args.collect_null or args.escalate or diagnostic_monitor is not None or
                    set(_pin_instances) != {cell.id for cell in cells} or
                    any(type(n) is not int or n not in AVAILABLE_LADDER for n in _pin_instances.values())):
                raise ValueError("invalid internal pin-null probe")
            cells = [replace(cell, instances=_pin_instances[cell.id]) for cell in cells]
        report["coverage"] = coverage(cells)
        pending = [cell.id for cell in cells if not saturation_exempt(cell) and cell.pin_required and not cell.instances]
        if pending and not args.escalate:
            # AN UNPINNED CELL SEARCHES; IT DOES NOT VETO THE OTHER SIXTEEN. Refusing the whole
            # tier here made every cell hostage to the flakiest one: through 2026-09-12 a single
            # cell that would not pin (t03's flat plateau, then t05/t06's unobservable GET cost)
            # repeatedly produced ZERO measurements and cost a full ~60 minute cycle each time.
            # The pinned cells still run one block against their measured floor -- the fast path is
            # unchanged -- and an unpinned cell falls back to searching its ladder, which is slower
            # and still yields a real comparison. The run says plainly which cells did that, so an
            # unpinned cell is visible and gets re-pinned, rather than silently costing everything.
            print("  UNPINNED, searching their ladders (slower; re-pin with --calibrate): "
                  + ",".join(pending), flush=True)
            report["unpinned_cells"] = pending
        # Standing nulls can use another server binary, but must use these exact harness bytes.
        # Capture before the quiet observer starts, and check again after its final sample so
        # fingerprinting itself never becomes foreign CPU work inside a measurement interval.
        report["receipt_harness_sha256"] = harness_fingerprint(ROOT)["sha256"]
        report["instrument_fingerprint"] = instrument_fingerprint(ROOT)
        # Freeze the chosen artifact before measurements. A missing control does not remove any
        # authorized workload; successful raw observations remain explicitly untrusted instead.
        control, control_error = None, None
        if not args.collect_null:
            try:
                from abba_standing_null import read_null
                control = read_null(args.null_result)
                from abba_evidence import match_null_identity
                match_null_identity(report, control)
            except (OSError, ValueError, TypeError, KeyError) as error:
                control = None
                control_error = f"standing null unavailable: {args.null_result}: {error}"
                print("ABBA UNTRUSTED: " + control_error + "; all measurements still run", flush=True)
        if holdout:
            from abba_holdout import CONTRACT, plan as holdout_plan
            from abba_evidence import validate_null
            if control_error:
                raise ValueError(control_error)
            validate_null(control, now=time.time())
            if (report["instrument_fingerprint"] != control["instrument_fingerprint"] or
                    report["cell_source"]["sha256"] != control["cell_source"]["sha256"] or
                    [cell_receipt(cell) for cell in cells] != [row["cell"] for row in control["cells"]]):
                raise ValueError("holdout null fingerprint/inventory differs; re-freeze before measuring")
            report.update(holdout_contract=CONTRACT, holdout_plan=holdout_plan(control))
            (out / "results.json").write_text(json.dumps(report, indent=2) + "\n")
        quiet_options = {"own_root_pid": os.getpid(), "window_seconds": WINDOW,
                         "ports": (args.port,), "sample_artifact": out / "quiet-samples.jsonl"}
        quiet = (diagnostic_monitor or QuietMonitor)(server_cpus, load_cpus, **quiet_options)
        quiet.start()  # Fail before reference builds, capability probes, or server boots.
        report["quiet_box"] = quiet.evidence()
        if not args.candidate.is_file() or not os.access(args.candidate, os.X_OK):
            raise RuntimeError(f"candidate executable unavailable: {args.candidate}")
        if args.collect_null:
            # Both arm names bind one campaign snapshot; never resolve a pushed
            # reference for an identical-byte instrument control.
            reference = args.candidate.resolve()
            provenance = {"source": "byte-identical null control", "commit": "not-a-code-comparison",
                          "sha256": sha256(reference)}
        else:
            reference, provenance = resolve_reference(args, out)
        report["reference"] = provenance
        store, binaries = stage_binaries(args, out,
            {"A": reference, "B": args.candidate.resolve()}, report)
        report["candidate"] = {"path": str(args.candidate.resolve()), "sha256": sha256(binaries["B"]),
                               "workspace_commit": git("rev-parse", "HEAD"),
                               "workspace_status": git("status", "--short")}
        if holdout and not (report["candidate"]["sha256"] == provenance["sha256"] == control["candidate"]["sha256"]):
            raise ValueError("holdout requires the published null's byte-identical binary in both arms")
        if sha256(binaries["A"]) != provenance["sha256"]:
            raise RuntimeError("reference changed while freezing campaign binaries")
        print(f"REFERENCE {provenance['source']} {provenance['commit']} sha256={provenance['sha256']}", flush=True)
        print(f"CANDIDATE {args.candidate} sha256={report['candidate']['sha256']}", flush=True)
        args.memtier = shutil.which(args.memtier)
        if not args.memtier:
            raise RuntimeError("memtier_benchmark not available")
        args.memtier = str(Path(args.memtier).resolve())
        runner = Runner(args, out, binaries, children)
        runner.binary_store = store
        runner.load_startup_seconds = diagnostic_load_startup_seconds
        if diagnostic_pin_load_workers:
            from abba_worker_affinity import WorkerAffinity
            runner.worker_affinity_factory = WorkerAffinity
        if diagnostic_profile:
            # Dormant imports are included in the instrument fingerprint. The normal
            # path neither imports the helper nor allocates any perf/profile state.
            from abba_profile import WindowProfile
            runner.profile_factory = WindowProfile
        report["environment"] = {"uname": list(os.uname()),
                                 "python_runtime": report["instrument_fingerprint"]["python"],
                                 "server_cpus": server_cpus,
                                 "server_physical": server_physical, "server_smt": server_smt,
                                 "load_physical": load_physical, "load_smt": load_smt,
                                 "load_instance_ceiling": min(args.max_instances, len(load_physical)),
                                 "load_cpus": load_cpus, "port": args.port,
                                 "permitted_ports": permitted_ports, "keys": workload_keys(cells),
                                 "data_bytes": workload_data_bytes(cells),
                                 "key_pattern": "P:P", "atomic": "per-cell",
                                 "split_ratio": split_ratio,
                                 "split_flip_auto": 0, "memtier_path": args.memtier,
                                 "memtier_sha256": sha256(Path(args.memtier)),
                                 "memtier_version": capture([args.memtier, "--version"]).stdout.strip(),
                                 "measurements_sha256": sha256(ROOT / "tests/gate_measurements.json"),
                                 **runner.population_environment()}
        from abba_reorder_control import attach
        attach(runner, report, cells)
        if not args.escalate and any(cell.ceiling_status for cell in cells):
            from abba_ceiling import validate_ceiling_controls
            plans = load_measurements()["ceiling_loads"]
            report["ceiling_loads"] = {cell.id: plans[cell.id] for cell in cells if cell.ceiling_status}
            validate_ceiling_controls(report, [cell_receipt(cell) for cell in cells])
        print(f"GEOMETRY server={args.server_cores} ({len(server_physical)} physical cores) "
              f"server-smt={args.server_smt or '(reserved)'} ({len(server_cpus)} threads) "
              f"load={args.load_cores} load-smt={args.load_smt or '(reserved)'} "
              f"port={args.port} allowed={permitted_ports[0]}-{permitted_ports[1]}; "
              f"Cell connections are TOTAL, shared across load instances. Split uses reviewed ratio {split_ratio}, flip=0.", flush=True)
        quiet.check()
        support = {arm: {name: accepted(binary, name, value) for name, value in
                        (("thread-mode", "1s"), ("read-local", 0), ("reorder", 0), ("x-ex-sched", 0),
                         ("databases", 1))}
                   for arm, binary in binaries.items()}
        quiet.check()
        report["accepted_knobs"] = support
        runner.database_support = {arm: values["databases"] for arm, values in support.items()}
        for cell in cells:
            row = {"cell": cell_receipt(cell), "verdict": "FAIL", "rounds": []}
            report["cells"].append(row)
            try:
                plans, row["notes"] = knob_plan(cell, support)
                row["knobs"] = plans
                for note in row["notes"]:
                    print(f"  {cell.id} COMPATIBILITY: {note}", flush=True)
                pinned = cell.depth > 1 and cell.instances and not args.escalate
                ladder = ((cell.instances,) if pinned else
                          tuple(sorted(set(LADDER) | ({24} if args.max_instances == 24 else set()) |
                                       ({cell.instances} if args.escalate and cell.instances else set()))))
                row["load_ladder"] = list(ladder)
                # Clearing the assessment pin matters even at --max-instances=1:
                # --escalate must prove its load floor with a higher probe, never borrow
                # the very stored saturation evidence the caller asked to ignore.
                assessed_cell = replace(cell, instances=0, ceiling_status="") if args.escalate else cell
                if pinned:
                    label = f"{cell.ceiling_status} saturation=UNPROVEN" if cell.ceiling_status else "PINNED"
                    print(f"  {cell.id} {label} load={cell.instances}; one ABBA block (4 measurements)", flush=True)
                    ceiling = min(args.max_instances, cell.conns, len(load_physical))
                    if cell.instances > ceiling:
                        raise ValueError(f"pinned load level {cell.instances} exceeds the instance/connection/"
                                         f"physical-core ceiling {ceiling}; provide its required load budget "
                                         "or re-pin it with --escalate")
                elif cell.depth > 1:
                    print(f"  {cell.id} {'ESCALATE ignores pin=' + str(cell.instances) if cell.instances else 'UNPINNED'}: "
                          f"searching load ladder {','.join(map(str, ladder))}; record the validated pin", flush=True)
                for n in ladder:
                    # Each generator owns at least one physical load core; its explicitly
                    # enabled SMT siblings travel with that core, not as another instance.
                    # At a small budget, assess the last possible block normally: an unproven
                    # plateau remains FAIL instead of attempting an impossible placement.
                    if n > args.max_instances or n > cell.conns or n > len(load_physical):
                        break
                    round_ = {"instances": n, "runs": []}
                    row["rounds"].append(round_)
                    for sequence, arm in enumerate(ORDER, 1):
                        quiet.check()
                        if diagnostic_monitor is not None:
                            quiet.set_phase(f"measurement:{cell.id}:n{n}:{sequence}:{arm}")
                        round_["runs"].append(runner.measure(cell, arm, sequence, n, plans[arm]))
                        if diagnostic_monitor is not None:
                            quiet.set_phase("between-measurements")
                        quiet.check()
                    bounds = NULL_MODE if args.collect_null or holdout else resolution_bounds(control, cell.id)
                    row["assessment"] = assess(assessed_cell, row["rounds"], bounds)
                    row["verdict"] = row["assessment"]["verdict"]
                    print_cell(row)
                    if saturation_done(assessed_cell, row["rounds"], bounds):
                        break
                    # For a VERDICT run an unstable block is permanent evidence, never an excuse to
                    # search for a later block that happens to pass -- that is re-rolling until green.
                    # CALIBRATION is the opposite problem. Its low rungs are DELIBERATELY unsaturated,
                    # so they are unstable by construction, and the search exists precisely to walk
                    # past them to the rung where the server saturates. Breaking on the first unstable
                    # block meant the ladder never advanced beyond n=1: on 2026-09-11 a 33-minute
                    # campaign measured 15 cells for one rung each and recorded zero floors.
                    if not row["assessment"]["measurement_valid"]:
                        reasons = row["assessment"].get("reasons", [])
                        incomplete = any("incomplete" in r or "failed ABBA" in r for r in reasons)
                        # "Still climbing" means the fastest arm gained MORE THAN THE NOISE over the
                        # previous rung -- a raw max is not enough, since a 0.5% rise inside a 3%
                        # spread is noise, and treating it as a climb would let an unstable
                        # confirmation probe be skipped. That is the p-hacking case, one rung up.
                        still_climbing = False
                        if len(row["rounds"]) >= 2:
                            last = paired(row["rounds"][-1]["runs"])
                            prev = paired(row["rounds"][-2]["runs"])
                            fast = max(last["reference_mean"], last["candidate_mean"])
                            before = max(prev["reference_mean"], prev["candidate_mean"])
                            gain = 100 * (fast / before - 1) if before > 0 else 0.0
                            noise = max(last["reference_spread_pct"], last["candidate_spread_pct"],
                                        prev["reference_spread_pct"], prev["candidate_spread_pct"])
                            still_climbing = gain > noise
                        # Three cases, and only one may continue:
                        #  * a VERDICT run: any invalid block is permanent (re-rolling is p-hacking);
                        #  * an INCOMPLETE measurement (crash, closed connection): permanent in every
                        #    mode -- a broken measurement says nothing about load, so searching past
                        #    it would pin a floor on evidence that does not exist;
                        #  * an unstable block that is NOT the current peak is the confirmation probe
                        #    above a candidate floor, and cannot be discarded to look for a kinder
                        #    one -- that is the same re-roll, one rung up.
                        # What remains is calibration walking past an unstable rung while the rate is
                        # still climbing: an unsaturated low rung, unstable by construction, and not a
                        # floor candidate at all.
                        if not args.escalate or incomplete or not still_climbing:
                            break
                if holdout or "null_sampling_policy" in report and row["verdict"] == "PASS":
                    def repeat_measure(arm, sequence, instances):
                        quiet.check()
                        result = runner.measure(cell, arm, sequence, instances, plans[arm])
                        quiet.check()
                        return result
                    def persist_sampling():
                        report["quiet_box"] = quiet.evidence()
                        report["elapsed_seconds"] = time.monotonic() - start
                        (out / "results.json").write_text(json.dumps(report, indent=2) + "\n")
                    if holdout:
                        from abba_holdout import collect
                        collect(assessed_cell, row, control, repeat_measure, persist_sampling)
                        print(f"  {cell.id} HOLDOUT sampling: {report['holdout_plan'][cell.id]}", flush=True)
                        print_cell(row)
                    else:
                        from abba_null_sampling import collect
                        collect(assessed_cell, row, repeat_measure, persist_sampling)
                        print(f"  {cell.id} NULL sampling: {row['null_sampling_plan']}", flush=True)
            except (InterruptedError, QuietViolation):
                raise
            except NotComparable as e:
                # Distinct from a measurement error: nothing went wrong with the box, the cell just
                # cannot be posed to this reference at all. Still a counted failure -- a tier that
                # skipped these quietly would report a clean gate while silently not testing them.
                row.pop("assessment", None)
                row.update(verdict="FAIL", reason=f"not comparable against this reference: {e}")
                print_cell(row)
            except Exception as e:
                row.pop("assessment", None)
                row.update(verdict="FAIL", reason=f"measurement error: {e}")
                print_cell(row)
            finally:
                children.close()
                report["quiet_box"] = quiet.evidence()
                report["elapsed_seconds"] = time.monotonic() - start
                (out / "results.json").write_text(json.dumps(report, indent=2) + "\n")
        # Join and take one final sample before producing a PASS/exit code. A
        # cleanup-only check in finally would run after Python chose that code.
        report["quiet_box"] = quiet.close()
        quiet.check()
        if harness_fingerprint(ROOT)["sha256"] != report["receipt_harness_sha256"]:
            invalidate_instrument("measurement harness changed during the ABBA tier")
            raise RuntimeError(report["reason"])
        if instrument_fingerprint(ROOT) != report["instrument_fingerprint"]:
            invalidate_instrument("measurement instrument changed during the ABBA tier")
            raise RuntimeError(report["reason"])
        children.close()
        report["complete"] = not children.active
        report["process_cleanup"] = dict(complete=not children.active, remaining=len(children.active))
        if sha256(ROOT / "tests/gate_measurements.json") != report["environment"]["measurements_sha256"]:
            raise RuntimeError("runtime measured inputs changed during campaign")
        if sha256(Path(args.memtier)) != report["environment"]["memtier_sha256"]:
            raise RuntimeError("generator changed during campaign")
        for arm, binary in binaries.items():
            store.verify(arm, binary)
        report["measurement_valid"] = diagnostic_monitor is None
        report["elapsed_seconds"] = time.monotonic() - start
        if args.escalate:
            # Calibration starts with unpinned INPUTS. Preserve that inventory,
            # but a confirmed live plateau is no longer a pending measurement.
            # Otherwise a successful --collect-null --escalate campaign fails
            # its final evidence check merely because its input was unmeasured.
            report["coverage"]["requested_pending_pins"] = report["coverage"]["pending_pins"][:]
            report["coverage"]["pending_pins"] = [row["cell"]["id"] for row in report["cells"]
                if not saturation_exempt(row["cell"]) and row.get("assessment", {}).get(
                    "load_selection", {}).get("status") != "CONFIRMED"]
        report["statistical_verdict"], report["worst_cell"] = overall(report["cells"])
        report["verdict"] = report["statistical_verdict"]
        if holdout:
            # Matching and independent validation must run even after an outside-
            # floor FAIL. Such a result is evidence, not an unreachable verifier.
            from abba_evidence import validate_holdout
            report["standing_null"] = match_null(report, control, now=time.time())
            from abba_standing_null import retain
            retain(control, out / "null-control.json")
            result = validate_holdout(report, control, now=time.time())
            report["holdout_resolution"] = result
            report["verdict"] = result["verdict"]
            (out / "holdout-resolution.json").write_text(json.dumps(result, indent=2) + "\n")
            print(f"HOLDOUT {result['verdict']}: fixed published floors; not a code-comparison PASS", flush=True)
        elif report["statistical_verdict"] in ("PASS", "UNRESOLVED"):
            report["verdict"] = "PARTIAL"
            if diagnostic_monitor is not None:
                report["null_control"] = {"verdict": "UNTRUSTED", "reason":
                    "background qualification is diagnostic only; not a standing null or a gate PASS"}
                print("BACKGROUND QUALIFICATION: raw cells pass; instrument remains UNTRUSTED", flush=True)
            elif args.collect_null:
                try:
                    report["null_control"] = null_result(report, now=time.time())
                except ValueError as error:
                    # A favorable code-comparison verdict can still fail the null's
                    # two-sided instrument check. Retain that distinct failure.
                    report["null_control"] = {"verdict": "FAIL", "reason": str(error)}
                    raise
                print("NULL CONTROL PASS: selected cells passed with byte-identical arms; not a code-comparison PASS", flush=True)
            else:
                try:
                    if control_error:
                        raise ValueError(control_error)
                    report["standing_null"] = match_null(report, control, now=time.time())
                    print(f"ABBA standing null TRUSTED: {report['standing_null']['sha256']}", flush=True)
                    # Retain the exact accepted control beside this comparison. Receipts use this
                    # frozen file, never a default path that another successful run may replace.
                    from abba_standing_null import retain
                    retain(control, out / "null-control.json")
                    if not args.only and report["statistical_verdict"] == "PASS":
                        report["comparison_trusted"] = True
                        report["verdict"] = "PASS"
                    elif report["statistical_verdict"] == "UNRESOLVED":
                        report["verdict"] = "UNRESOLVED"
                except (OSError, ValueError, TypeError, KeyError) as error:
                    report["standing_null"] = {"status": "UNTRUSTED", "reason": str(error)}
                    print(f"ABBA UNTRUSTED: {error}; raw assessments retained", flush=True)
        from abba_evidence import resolution_summary, resolution_text
        report["resolution_summary"] = resolution_summary(report, None if args.collect_null else control)
        print("ABBA resolution: " + resolution_text(report["resolution_summary"]), flush=True)
        print(f"ABBA {args.subset} {report['verdict']} worst={report['worst_cell']} "
              f"({len(cells)}/{report['cell_source']['total_cells']} cells); results={out / 'results.json'}", flush=True)
        rc = 1 if report["verdict"] == "FAIL" else 3 if report["verdict"] in ("PARTIAL", "UNRESOLVED") else 0
    except Skip as e:
        report.update(verdict="SKIP", reason=str(e))
        print(f"ABBA SKIP — NOT A PASS: {e}", file=sys.stderr, flush=True)
        rc = 3
    except (Exception, KeyboardInterrupt) as e:
        report.update(verdict="FAIL", reason=f"{type(e).__name__}: {e}", comparison_trusted=False)
        if isinstance(e, QuietViolation):
            invalidate_instrument(report["reason"])
        print(f"ABBA FAIL: {report['reason']}", file=sys.stderr, flush=True)
        rc = 1
    finally:
        # Complete reaping even if the user presses Ctrl-C again during teardown.
        for sig in (signal.SIGINT, signal.SIGTERM):
            signal.signal(sig, signal.SIG_IGN)
        children.close()
        if quiet is not None:
            report["quiet_box"] = quiet.close()
            # A reference-resolution SKIP or other error can finish before the
            # normal final check. Contention still outranks that outcome, including
            # interference first discovered by the observer's cleanup sample.
            try:
                quiet.check()
            except QuietViolation as exc:
                if report.get("measurement_valid") is not False:
                    print(f"ABBA FAIL: {exc}", file=sys.stderr, flush=True)
                invalidate_instrument(f"QuietViolation: {exc}")
                rc = 1
        report["elapsed_seconds"] = time.monotonic() - start
        (out / "results.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"ABBA elapsed={report['elapsed_seconds']:.1f}s; {out / 'results.json'}", flush=True)
        for sig, handler in old_handlers.items():
            signal.signal(sig, handler)
        os.sched_setaffinity(0, original_affinity)
    return rc


def self_test():
    import contextlib
    import io
    import unittest
    from unittest import mock
    from _abba_test_fixtures import quiet_record, saturation_record, workload_record
    (ROOT / "build").mkdir(exist_ok=True)

    def wait_pidfile(path, deadline):
        # Creation is not publication: an old/non-atomic writer may still expose an
        # empty or incomplete value. Keep the caller's deadline across all retries.
        while True:
            try:
                return int(path.read_text())
            except (FileNotFoundError, ValueError) as error:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise AssertionError(f"timed out waiting for complete PID in {path}") from error
                time.sleep(min(.01, remaining))

    def wait_stopped(pid, deadline):
        status = Path(f"/proc/{pid}/stat")
        while True:
            try:
                state = status.read_text().rsplit(")", 1)[1].split()[0]
            except (FileNotFoundError, ProcessLookupError):
                return  # Reaping can win at any read, not just the final assertion.
            if state in {"Z", "X", "x"}:
                return
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError(f"PID {pid} did not stop: state={state}")
            time.sleep(min(.01, remaining))

    class ABBA(unittest.TestCase):
        @classmethod
        def setUpClass(cls):
            # Immutable input for serverless orchestration fixtures only. The
            # dedicated changed-harness/instrument controls override these mocks;
            # production main() still computes both fingerprints before AND after.
            cls.fixture_harness = harness_fingerprint(ROOT)
            cls.fixture_instrument = instrument_fingerprint(ROOT)
            cls.fixture_git = {args: git(*args) for args in (("rev-parse", "HEAD"), ("status", "--short"))}

        def setUp(self):
            from _abba_test_fixtures import compact_json_fixture
            from types import SimpleNamespace
            compact_json_fixture(self)
            # The campaign is mocked; its disk input must be mocked as well.
            # abba_binaries' dedicated boundary controls exercise the real
            # low-space refusal, independent of the developer's build volume.
            disk = mock.patch("abba_binaries.shutil.disk_usage",
                              return_value=SimpleNamespace(free=1 << 50))
            disk.start()
            self.addCleanup(disk.stop)
            original_git = git
            patcher = mock.patch(__name__ + ".git", side_effect=lambda *args:
                                 self.fixture_git[args] if args in self.fixture_git else original_git(*args))
            patcher.start()
            self.addCleanup(patcher.stop)
            for name, value in (("harness_fingerprint", self.fixture_harness),
                                ("instrument_fingerprint", self.fixture_instrument),
                                ("instrument_digest", self.fixture_instrument["sha256"])):
                patcher = mock.patch(__name__ + "." + name, return_value=value)
                patcher.start()
                self.addCleanup(patcher.stop)
            # read_local=0, matching the real h01 and keeping threshold tests independent of the
            # read-local floor; the read-local cases construct their own cell with it enabled.
            self.cell = Cell("h01", "1s", 0, 0, 0, "GET", 32, 512)
            # Serverless loop tests replace the selected-CPU observer too. Dedicated
            # negative controls below inject failures through the same main path.
            self.quiet = mock.Mock()
            self.quiet.evidence.return_value = quiet_record()
            self.quiet.close.return_value = quiet_record(samples=3)
            patcher = mock.patch(__name__ + ".QuietMonitor", return_value=self.quiet)
            self.quiet_factory = patcher.start()
            self.addCleanup(patcher.stop)

        def test_optional_cell_fields_are_strict_and_part_of_calibration_shape(self):
            from gate_measurements import shape
            original = read_cells(ROOT / "docs/lbplanner/generic-cells.txt")
            self.assertEqual(len(original), 14)
            self.assertTrue(all(not (c.server_flags or c.dbs or c.poll or c.keys) for c in original))
            self.assertNotIn("dbs", coverage(original))
            template = (ROOT / "docs/lbplanner/generic-cells.txt").read_text().splitlines()[0]
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
                source = Path(directory) / "cells.txt"
                source.write_text(template + " | srv=--databases 16 | dbs=-1 | poll=info1hz | keys=40000000\n")
                cell = read_cells(source)[0]
                self.assertEqual((cell.dbs, cell.poll, cell.key_count, cell.database_keys(15)),
                                 (16, "info1hz", 40000000, 2500000))
                self.assertNotEqual(shape(cell), shape(original[0]))
                for option in ("srv=--databases 16 | dbs=17", "dbs=-1", "dbs=16", "dbs=x",
                               "srv=--databases 16 | srv=--databases 32", "poll=info2hz", "keys=-1",
                               "srv=--port 8000", "srv=--read-local=0", 'srv=--databases "16',
                               "srv=--databases 0", "srv=--databases", "unknown=1", ""):
                    source.write_text(template + " | " + option + "\n")
                    with self.subTest(option=option), self.assertRaises(ValueError):
                        read_cells(source)
                source.write_text(template + " | dbs=0 | keys=0 | poll=0\n")
                self.assertEqual(read_cells(source)[0], original[0])
            # Literal argv parsing, never shell expansion.
            self.assertEqual(server_arguments('--logfile "literal $(touch nope)"'),
                             ["--logfile", "literal $(touch nope)"])

        def test_multidb_cell_inventory_and_exact_connection_assignment(self):
            cells = read_cells(ROOT / "docs/lbplanner/multidb-cells.txt")
            self.assertEqual([c.id for c in cells],
                ["h05m", "h06m", "p8gm", "p8sm", "d32gm_l1", "d32sm_l1", "x9m_32_l0", "m8gm_l0"])
            self.assertEqual([(c.mode, c.read_local) for c in cells[4:6]], [("2s", 1)] * 2)
            self.assertEqual(cells[6].mix, "9:1")
            self.assertTrue(all((c.dbs, c.conns, c.instances, c.metric) == (16, 512, 8, "rate") for c in cells))
            self.assertTrue(all(sum(c.database_keys(d) for d in range(16)) == KEYS for c in cells))
            for n in (1, 2, 4, 8, 12, 16, 24):
                for conns in (512, 513):
                    layout = load_layout(list(range(32, 112)), n, conns, 16)
                    indices, assigned_cpus = [], []
                    for placement in layout:
                        assigned = [placement["connection_start"] + i * placement["connection_stride"]
                                    for i in range(placement["threads"] * placement["clients"])]
                        self.assertTrue(all(i % 16 == placement["database"] for i in assigned))
                        indices.extend(assigned)
                        assigned_cpus.extend(placement["cpus"])
                    self.assertEqual(sorted(indices), list(range(conns)))
                    self.assertEqual(len(layout), max(n, 16))
                    self.assertEqual(sorted(assigned_cpus), list(range(32, 112)))
            mainline = load_layout(list(range(32, 112)), 8, 512, 16)
            smoke = load_layout(list(range(120, 128)), 8, 512, 16)
            self.assertEqual(sum(p["threads"] for p in mainline), 64)
            self.assertEqual(sum(p["threads"] for p in smoke), 16)
            self.assertTrue(all(p["threads"] * p["clients"] == 32 for p in mainline + smoke))

        def test_multidb_population_and_select_witness_reject_db0_only_load(self):
            import copy
            from types import SimpleNamespace
            cell = read_cells(ROOT / "docs/lbplanner/multidb-cells.txt")[1]
            selected = [0]
            def reply(*args):
                if args[0] == "SELECT":
                    selected[0] = args[1]
                    return b"OK"
                if args[0] == "DBSIZE":
                    return cell.database_keys(selected[0])
                if args[0] == "STRLEN":
                    return 64
                self.fail(args)
            conn = mock.Mock()
            conn.must.side_effect = reply
            children = mock.Mock()
            children.start.return_value.wait.return_value = 0
            runner = Runner(SimpleNamespace(server_cores="112-119", server_smt="", load_cores="120-127",
                load_smt="", port=9090, memtier="never-executed-memtier"), Path("/unused"), {}, children)
            population = runner.populate(cell, "A", conn, Path("/unused"))
            self.assertEqual(population["database_counts"], {str(d): 125000 for d in range(16)})
            self.assertEqual(selected[0], 0)
            self.assertEqual(children.start.call_count, 16)
            self.assertEqual(children.stop.call_count, 16)
            layout = load_layout(runner.load_cpus, 8, 512, 16)
            argv = [runner.memtier(p, cell=cell) + workload_arguments(cell) for p in layout]
            run = dict(population=population, configured_databases=16,
                       database_counts_after=population["database_counts"], load_layout=layout, load_argv=argv,
                       server_argv=["server", "--databases", "16"])
            require_cell_options_evidence(cell, run)
            for mutate in (lambda r: r["database_counts_after"].update({"7": 0}),
                           lambda r: r.update(configured_databases=1),
                           lambda r: r.update(configured_databases=32),
                           lambda r: r["server_argv"].pop(),
                           lambda r: r["load_argv"][7].remove("--select-db=7"),
                           lambda r: r["load_layout"][7].update(connection_start=0)):
                broken = copy.deepcopy(run)
                mutate(broken)
                with self.assertRaises(RuntimeError):
                    require_cell_options_evidence(cell, broken)
            conn.must.side_effect = lambda *args: 0 if args[0] == "DBSIZE" and selected[0] == 7 else reply(*args)
            with self.assertRaisesRegex(RuntimeError, "per-DB population differs"):
                database_counts(conn, cell)
            self.assertEqual(selected[0], 0)

        def test_server_flags_reach_both_arm_boots(self):
            from types import SimpleNamespace
            cell = read_cells(ROOT / "docs/lbplanner/multidb-cells.txt")[1]
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
                children = mock.Mock()
                children.start.side_effect = RuntimeError("intercepted before boot")
                runner = Runner(SimpleNamespace(server_cores="112-119", server_smt="", load_cores="120-127",
                    load_smt="", port=9090), Path(directory), {"A": Path("pre"), "B": Path("post")}, children)
                for sequence, arm in enumerate(("A", "B"), 1):
                    with mock.patch(__name__ + ".require_unbound_port"), contextlib.redirect_stdout(io.StringIO()), \
                            self.assertRaisesRegex(RuntimeError, "intercepted before boot"):
                        runner.measure(cell, arm, sequence, 8, {})
                    command = children.start.call_args.args[0]
                    self.assertEqual(command[-2:], ["--databases", "16"])
                    self.assertEqual(command[3], runner.binaries[arm])

        def test_fused_only_smoke_needs_no_unmeasured_split_ratio(self):
            from types import SimpleNamespace
            args = SimpleNamespace(cells=ROOT / "docs/lbplanner/multidb-cells.txt", subset="full", only="h06m")
            self.assertEqual(selected_split_ratio(args, 8), "not-applicable (1s only)")
            self.assertEqual(selected_split_ratio(args, 32), measured_ratio("abba", 32))
            args.only = "d32gm_l1"
            with self.assertRaisesRegex(ValueError, "no reviewed abba io:ex ratio"):
                selected_split_ratio(args, 8)

        def test_info_poller_cadence_bad_replies_and_throughput_exclusion(self):
            import copy
            from types import SimpleNamespace
            records = []
            for corrupt in ("", "late", "reply"):
                poller = InfoPoller.__new__(InfoPoller)
                tick = [10.]
                poller.record = dict(started_monotonic=10., polls=[], error=None)
                poller.lock = threading.Lock()
                def wait(delay):
                    tick[0] += delay + (1.1 if corrupt == "late" else 0)
                    return len(poller.record["polls"]) == 3
                poller.stopping = SimpleNamespace(wait=wait)
                poller.conn = mock.Mock()
                poller.conn.must.return_value = b"bad" if corrupt == "reply" else b"# Keyspace\r\ndb0:keys=1\r\n"
                with mock.patch.object(time, "monotonic", side_effect=lambda: tick[0]):
                    poller.run()
                if corrupt:
                    with self.assertRaises(RuntimeError):
                        poller.check()
                else:
                    poller.check()
                    self.assertEqual(len(poller.record["polls"]), 3)
                    records.append(poller.record)
            cell = replace(self.cell, poll="info1hz")
            record = dict(records[0], completed_polls=3, stopped_monotonic=13.)
            run = dict(configured_databases=1, info_poller=record, window_seconds=2., midpoint_monotonic=11.5, commands=100,
                central_info_polls=dict(before=1, after=3, subtracted=2),
                info_before=dict(total_commands_processed="100"), info_after=dict(total_commands_processed="203"))
            require_cell_options_evidence(cell, run)
            for mutate in (lambda r: r["info_poller"].update(error="missed period"),
                           lambda r: r["info_poller"]["polls"].pop(),
                           lambda r: r["central_info_polls"].update(subtracted=0),
                           lambda r: r["central_info_polls"].update(before=0, after=2),
                           lambda r: r["info_poller"].update(stopped_monotonic=11.),
                           lambda r: r.update(commands=102)):
                broken = copy.deepcopy(run)
                mutate(broken)
                with self.assertRaises(RuntimeError):
                    require_cell_options_evidence(cell, broken)

        def pin_fixture(self, lower=1, trials=()):
            serial = 0
            def samples(n, rates):
                nonlocal serial
                result = []
                for values in rates:
                    serial += 1
                    result.append(dict(instances=n, order=list(ORDER), rates=values,
                        busy_pct=[99.] * 4, saturation_pct=[99.] * 4, report_sha256=f"{serial:064x}"))
                return result
            return dict(schema=1, method=PIN_METHOD, rate_instances=lower,
                confirmation_instances=LADDER[LADDER.index(lower) + 1], ladder=list(LADDER),
                binary_sha256="a" * 64, limits=None, selected_instances=None,
                noise=samples(16, [[100, 103, 99, 100], [100, 99, 103, 100]]),
                trials=[dict(instances=n, samples=samples(n, rates)) for n, rates in trials])

        def test_variance_pin_noisy_cell_escalates_even_when_rate_is_flat(self):
            quiet = [100, 100.2, 100.4, 100]
            biased = [100, 92.4, 92.4, 100]
            scattered = [100, 103, 97, 100]  # zero paired delta, 6% B spread
            evidence = self.pin_fixture(trials=[(1, [quiet, biased]), (2, [scattered] * 2),
                                               (4, [biased] * 2), (8, [quiet] * 2)])
            result = select_variance_pin(evidence)
            self.assertEqual((result["status"], result["selected_instances"]), ("PIN", 8))
            self.assertEqual([r["passed"] for r in result["tested_rungs"]], [False, False, False, True])
            self.assertEqual(result["limits"]["absolute_delta_pct"], 1.)
            self.assertAlmostEqual(result["limits"]["arm_spread_pct"], 400 / 101)

        def test_variance_pin_quiet_cell_keeps_its_saturation_rung(self):
            evidence = self.pin_fixture(lower=4, trials=[(4, [[100, 100, 100, 100]] * 2)])
            self.assertEqual(select_variance_pin(evidence)["selected_instances"], 4)

        def test_variance_pin_exhaustion_does_not_award_the_ceiling(self):
            evidence = self.pin_fixture(trials=[(n, [[100, 108, 108, 100]] * 2) for n in LADDER])
            result = select_variance_pin(evidence)
            self.assertEqual((result["status"], result["selected_instances"]), ("EXHAUSTED", None))

        def test_variance_pin_bounds_are_frozen_and_pilots_cannot_raise_paired_ceiling(self):
            evidence = self.pin_fixture(trials=[(1, [[100, 100, 100, 100]] * 2)])
            before = select_variance_pin(evidence)["limits"]
            evidence["trials"][0]["samples"][0]["rates"] = [100, 1000, 1, 100]
            result = select_variance_pin(evidence)
            self.assertEqual(result["limits"], before)
            self.assertIsNone(result["selected_instances"])
            for pilot in evidence["noise"]:
                pilot["rates"] = [100, 110, 110, 100]
            self.assertEqual(select_variance_pin(evidence)["limits"]["absolute_delta_pct"], MAX_SPREAD)

        def test_variance_pin_rejects_missing_reused_skipped_and_unsaturated_evidence(self):
            import copy
            evidence = self.pin_fixture(trials=[(1, [[100, 100, 100, 100]] * 2)])
            for mutate in (
                    lambda v: v["noise"].pop(),
                    lambda v: v["trials"][0]["samples"].pop(),
                    lambda v: v["trials"][0].update(instances=2),
                    lambda v: v["trials"][0]["samples"][0].update(report_sha256=v["noise"][0]["report_sha256"]),
                    lambda v: v["trials"][0]["samples"][0].update(saturation_pct=[50.] * 4),
                    lambda v: v["noise"][0].update(rates=[float("nan")] * 4),
                    lambda v: v["noise"][0].update(order=["A", "A", "B", "B"]),
                    lambda v: v.update(rate_instances=8),
                    lambda v: v.update(note="hand edit"),
                    lambda v: v["trials"].append(copy.deepcopy(v["trials"][0]))):
                broken = copy.deepcopy(evidence)
                mutate(broken)
                with self.assertRaises(ValueError):
                    select_variance_pin(broken)

        def test_pin_dispatch_uses_identical_arms_and_the_validated_atomic_writer(self):
            import copy
            import gate_measurements as ledger
            from types import SimpleNamespace
            fingerprint = instrument_fingerprint(ROOT)
            epoch, ticks = 1_789_000_000., [0.]
            original_gmtime = time.gmtime
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
                directory = Path(temporary)
                binary, source, config = (directory / name for name in ("binary", "cells", "config.json"))
                binary.write_bytes(b"unit fixture, must never execute")
                binary.chmod(0o700)
                source.write_text("pin-cell | 1s | rl=0 | ov=0 | ro=0 | MGET | p32 | 512 | - | - | -\n")
                config.write_text(json.dumps(ledger.load()))
                cell = read_cells(source)[0]
                argv = ["abbagate.py", "--pin", "--only", cell.id, "--candidate", str(binary),
                        "--cells", str(source), "--output", str(directory / "pin"), "--memtier", sys.executable,
                        "--server-cores", "0-31", "--server-smt", "", "--load-cores", "32-111", "--load-smt", ""]
                with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, {}, clear=True):
                    args = parse_args()
                placement = dict(server_physical=list(range(32)), server_smt=[],
                    load_physical=list(range(32, 112)), load_smt=[], split_ratio="16:16")
                environment = dict(**placement, server_cpus=list(range(32)), load_cpus=list(range(32, 112)),
                    load_instance_ceiling=16, port=8700, permitted_ports=[8700, 8700], keys=KEYS,
                    data_bytes=64, key_pattern="P:P", atomic="per-cell", split_flip_auto=0,
                    uname=list(os.uname()), python_runtime=fingerprint["python"],
                    memtier_sha256=sha256(Path(sys.executable).resolve()), memtier_version="unit",
                    memtier_path=str(Path(sys.executable).resolve()), population_by_arm={"B": "wire"},
                    measurements_sha256=sha256(ROOT / "tests/gate_measurements.json"))

                def calibrate(options):
                    rounds = []
                    for i, n in enumerate((1, 2), 1):
                        rounds.append(dict(instances=n, runs=[dict(arm="B", rate=100., latency_ms=1.,
                            busy_pct=99., commands=1000, complete=True, instances=n, pid=123,
                            artifacts=f"{cell.id}/n{n}-{i}-B", window_seconds=10., midpoint_monotonic=6.,
                            calibration_only=True, population_reused=i > 1, **workload_record(cell),
                            load_layout=load_layout(environment["load_cpus"], n, cell.conns),
                            saturation=saturation_record(window_seconds=10))]))
                    report = dict(schema=1, run_kind="load-calibration", verdict="PIN", complete=True,
                process_cleanup=dict(complete=True, remaining=0),
                        measurement_valid=False, normal_gate_eligible=False, comparison_trusted=False,
                        order=["B"], window_seconds=10, elapsed_seconds=30,
                        started_utc=time.strftime("%Y-%m-%dT%H:%M:%SZ", original_gmtime(epoch)),
                        instrument_fingerprint=fingerprint, candidate={"sha256": sha256(options.candidate)},
                        cell_source=dict(path=str(source.resolve()), text=source.read_text(),
                            sha256=sha256(source), total_cells=1), environment=environment,
                        coverage=dict(ids=[cell.id], count=1), cells=[dict(cell=cell_receipt(cell), status="PIN", rounds=rounds)],
                        quiet_box=quiet_record(cpus=range(112), started_at=epoch, finished_at=epoch + 30,
                                               samples=31, window_seconds=10))
                    options.output.mkdir()
                    (options.output / "results.json").write_text(json.dumps(report))
                    ticks[0] = 30.
                    return 3

                class Quiet:
                    def __init__(self, *args, **kwargs): self.started = ticks[0]
                    def start(self): pass
                    def check(self): pass
                    def evidence(self):
                        return quiet_record(cpus=range(112), started_at=epoch + self.started,
                            finished_at=epoch + ticks[0], samples=int(ticks[0] - self.started) + 1)
                    def close(self): return self.evidence()

                calls = []
                def measure(runner, measured_cell, arm, sequence, instances, knobs):
                    self.assertEqual(runner.binaries["A"].read_bytes(), runner.binaries["B"].read_bytes())
                    calls.append((instances, arm))
                    ticks[0] += 20.
                    pilot = runner.out.name.startswith("noise")
                    rates = [100, 103, 99, 100] if pilot else (
                        [100, 94, 94, 100] if instances < 8 else [100, 100.2, 100.4, 100])
                    return dict(arm=arm, rate=rates[sequence - 1], busy_pct=99., latency_ms=1.,
                        commands=2000, complete=True, instances=instances, pid=1000 + len(calls),
                        artifacts=f"{cell.id}/n{instances}-{sequence}-{arm}", window_seconds=20.,
                        midpoint_monotonic=11., saturation=saturation_record(),
                        load_layout=load_layout(environment["load_cpus"], instances, cell.conns))

                original_writer = ledger.write_calibration
                with mock.patch("load_calibration.main", side_effect=calibrate), \
                     mock.patch.object(Runner, "measure", measure), \
                     mock.patch(__name__ + ".QuietMonitor", Quiet), \
                     mock.patch(__name__ + ".accepted", return_value=True), \
                     mock.patch(__name__ + ".check_placement"), \
                     mock.patch(__name__ + ".git", return_value="unit"), \
                     mock.patch(__name__ + ".capture", return_value=SimpleNamespace(stdout="unit")), \
                     mock.patch(__name__ + ".harness_fingerprint", return_value={"sha256": "f" * 64}), \
                     mock.patch(__name__ + ".instrument_fingerprint", return_value=fingerprint), \
                     mock.patch.object(os, "sched_setaffinity"), \
                     mock.patch.object(subprocess, "Popen", side_effect=AssertionError("unit test started a process")), \
                     mock.patch.object(time, "time", side_effect=lambda: epoch + ticks[0]), \
                     mock.patch.object(time, "monotonic", side_effect=lambda: ticks[0]), \
                     mock.patch.object(time, "gmtime", side_effect=lambda seconds=None:
                         original_gmtime(epoch + ticks[0] if seconds is None else seconds)), \
                     mock.patch.object(ledger, "write_calibration", side_effect=lambda path, cells:
                         original_writer(path, cells, config)) as writer, \
                     mock.patch.dict(os.environ, {}, clear=True), \
                     contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    rc = main(args)
                report_path = directory / "pin/results.json"
                report = read_json(report_path)
                self.assertEqual(rc, 3, report)
                writer.assert_called_once()
                self.assertEqual(calls, [(n, arm) for n in (16, 16, 1, 1, 2, 2, 4, 4, 8, 8) for arm in ORDER])
                saved = ledger.load(config)
                floor = saved["load_floors"][cell.id]
                self.assertEqual((floor["instances"], floor["variance_pin"]["rate_instances"]), (8, 1))
                self.assertEqual(floor["observed_rate"]["order"], list(ORDER))
                before = config.read_bytes()
                # Replay fails closed even when the serialized PIN was left green.
                for mutate in (
                        lambda r: r["cells"][0]["pin"].update(selected_instances=16),
                        lambda r: r["cells"][0]["trials"].pop(0),
                        lambda r: r["cells"][0]["noise_reports"][0]["candidate"].update(sha256="b" * 64),
                        lambda r: r["cells"][0]["trials"][0]["reports"][0]["cells"][0]["rounds"][0]["runs"][0].update(complete=False),
                        lambda r: r["cells"][0]["trials"][0]["reports"][0]["quiet_box"].update(complete=False),
                        lambda r: r["rate_calibration"]["cells"][0]["rounds"].pop()):
                    broken = copy.deepcopy(report)
                    mutate(broken)
                    report_path.write_text(json.dumps(broken))
                    with self.assertRaises(ValueError):
                        original_writer(report_path, [cell], config)
                    self.assertEqual(config.read_bytes(), before)

        def test_full_coverage_preserves_original_axes_and_restores_multikey(self):
            from itertools import product
            cells = read_cells(ROOT / "tests/headline_cells.txt")
            self.assertEqual(len(cells), 181)   # t00 is the reported-only tail warmup
            self.assertTrue(all(cell.read_local == cell.reorder == 0
                                for cell in cells if cell.mode == "2s"))
            original = [cell for cell in cells if cell.id.startswith("h")]
            self.assertEqual(len(original), 64)
            axes = lambda cell: (cell.mode, cell.read_local, cell.overlap, cell.reorder, cell.op, cell.depth)
            self.assertEqual({axes(cell) for cell in original},
                             {(mode, rl if mode == "1s" else 0, ov, ro if mode == "1s" else 0, op, depth)
                              for mode, rl, ov, ro, op, depth in product(("1s", "2s"), (0, 1), (0,), (0, 1), ("GET", "SET"), (1, 32))})
            multi = [cell for cell in cells if cell.id.startswith("m")]
            self.assertEqual({axes(cell) for cell in multi},
                             {(mode, rl if mode == "1s" else 0, ov, ro if mode == "1s" else 0, op, depth)
                              for mode, rl, ov, ro, op, depth in product(("1s", "2s"), (0, 1), (0,), (0, 1), ("MGET", "MSET"), (1, 8, 32))})
            self.assertEqual(len(multi), 96)
            self.assertEqual({cell.atomic for cell in cells}, {0, 1})
            self.assertEqual({cell.conns for cell in cells}, {512, 2048})

        def test_smoke_is_eighteen_justified_cells_not_a_cross_product(self):
            cells = selected_cells(read_cells(ROOT / "tests/headline_cells.txt"), "smoke")
            self.assertEqual(len(cells), 18)
            for mode in ("1s", "2s"):
                sweep = [cell for cell in cells if cell.mode == mode and cell.op == "GET"]
                self.assertEqual({(cell.read_local, cell.overlap, cell.reorder) for cell in sweep},
                                 ({(1, 0, 1), (0, 0, 1), (0, 0, 0)} if mode == "1s" else {(0, 0, 0)}))
                self.assertTrue(all(cell.depth == 32 for cell in sweep))
                tail = [cell for cell in cells if cell.mode == mode and cell.op == "REORDER"]
                # Fused carries reorder off AND on against long blockers. Split retains
                # the historical observations at reorder off on the same 8:2 mix.
                self.assertEqual({cell.reorder for cell in tail}, {0, 1} if mode == "1s" else {0})
                self.assertTrue(all(cell.depth > 1 and cell.metric == "p999_ms" for cell in tail))
                self.assertTrue(all(cell.mix == "8:2" for cell in tail))
            # The synergy pair: everything on, and the same with reorder off, so reorder's
            # contribution is measured in the posture it ships in rather than in isolation.
            synergy = {(c.read_local, c.overlap, c.reorder) for c in cells
                       if c.op == "REORDER" and c.read_local}
            self.assertEqual(synergy, {(1, 0, 1), (1, 0, 0)})
            self.assertEqual({cell.op for cell in cells}, {"GET", "SET", "MGET", "MSET", "REORDER"})
            self.assertIn(1, {cell.depth for cell in cells})

        def test_arbitrary_workloads_issue_eight_keys_and_correct_mix_direction(self):
            for op in ("MGET", "MSET", "MSETNX"):
                args = workload_arguments(replace(self.cell, op=op))
                command = next(arg for arg in args if arg.startswith("--command="))
                self.assertEqual(command.count("__key__"), 8)
                self.assertEqual(command.count("__data__"), 0 if op == "MGET" else 8)
                self.assertTrue(command.startswith("--command=" + op + " "))
            self.assertEqual(workload_arguments(replace(self.cell, op="MIX", mix="7:1")), ["--ratio=1:7"])
            args = workload_arguments(replace(self.cell, op="MIX8", mix="18:14"))
            self.assertEqual([arg for arg in args if arg.startswith("--command-ratio=")],
                             ["--command-ratio=18", "--command-ratio=14"])
            args = workload_arguments(replace(self.cell, op="REORDER", mix="95:5"))
            self.assertIn("--command=BITCOUNT blocker:__key__", args)
            self.assertFalse(any("BLPOP" in arg or "MGET" in arg for arg in args))

            # Check the complete argv boundary: validating workload_arguments
            # alone missed the conflicting --key-pattern supplied by Runner.
            from types import SimpleNamespace
            runner = Runner(SimpleNamespace(server_cores="0-1", server_smt="", load_cores="2-3",
                            load_smt="", port=9090, memtier="never-executed-memtier"),
                            Path("/unused"), {}, Children())
            layout = {"cpus": [2, 3], "threads": 2, "clients": 2}
            self.assertIn("--key-pattern=P:P", runner.memtier(layout))  # wire population
            for op in ("GET", "SET", "MIX", "MGET", "MSET", "MSETNX", "MIX8", "REORDER"):
                cell = replace(self.cell, op=op, mix="7:1")
                argv = runner.memtier(layout, cell=cell) + workload_arguments(cell)
                commands = [arg for arg in argv if arg.startswith("--command=")]
                native_patterns = [arg for arg in argv if arg.startswith("--key-pattern=")]
                command_patterns = [arg for arg in argv if arg.startswith("--command-key-pattern=")]
                with self.subTest(op=op):
                    if commands:
                        self.assertEqual(native_patterns, [])
                        self.assertEqual(command_patterns, ["--command-key-pattern=P"] * len(commands))
                    else:
                        self.assertEqual(native_patterns, ["--key-pattern=P:P"])
                        self.assertEqual(command_patterns, [])

        def test_l4_cells_cover_sizes_modes_and_controls_without_borrowed_pins(self):
            from itertools import product
            from types import SimpleNamespace
            cells = read_cells(ROOT / "tests/l4_cells.txt")
            self.assertEqual(len(cells), 16)
            self.assertEqual({(c.mode, c.op, c.data_bytes) for c in cells},
                             set(product(("1s", "2s"), ("MSET", "MSETNX", "GET", "MGET"), (256, 1024))))
            self.assertTrue(all((c.read_local, c.overlap, c.reorder, c.atomic, c.depth, c.conns,
                                 c.instances, c.metric) == (0, 0, 0, 1, 8, 512, 0, "rate") for c in cells))
            self.assertEqual(workload_data_bytes(cells), {c.id: c.data_bytes for c in cells})
            self.assertEqual(workload_data_bytes(cells[:4]), 256)
            self.assertEqual(workload_data_bytes([self.cell]), 64)
            runner = Runner(SimpleNamespace(server_cores="0-1", server_smt="", load_cores="2-3",
                            load_smt="", port=9090, memtier="never-executed-memtier"),
                            Path("/unused"), {}, Children())
            layout = dict(cpus=[2, 3], threads=2, clients=2)
            for cell in cells:
                with self.subTest(cell=cell.id):
                    argv = runner.memtier(layout, cell=cell) + workload_arguments(cell)
                    self.assertEqual(argv[argv.index("-d") + 1], str(cell.data_bytes))
                    self.assertEqual(workload_command_names(cell), (cell.op,))
                    commands = [arg for arg in argv if arg.startswith("--command=")]
                    if cell.op != "GET":
                        self.assertEqual(len(commands), 1)
                        self.assertTrue(commands[0].startswith("--command=" + cell.op + " "))
                        self.assertEqual(commands[0].count("__key__"), 8)
                        self.assertEqual(commands[0].count("__data__"), 0 if cell.op == "MGET" else 8)
                        self.assertNotIn("--key-pattern=P:P", argv)

        def test_bad_sized_cells_cannot_silently_measure_64_bytes(self):
            template = "u01 | 1s | rl=0 | ov=0 | ro=0 | {} | p8 | 512 | - | - | - | atomic=1 | score=rate | mix=- | smoke=0\n"
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as folder:
                path = Path(folder) / "cells.txt"
                for op in ("GET:0", "GET:-1", "GET:0256", "GET:256:1024", "GET:",
                           "GET:256x", "REORDER:256", "MIX:256", "MSETN:256"):
                    path.write_text(template.format(op))
                    with self.subTest(op=op), self.assertRaisesRegex(ValueError, "OP:BYTES"):
                        read_cells(path)
                path.write_text(" | ".join(template.format("GET:256").split("|")[:11]) + "\n")
                with self.assertRaisesRegex(ValueError, "15-field"):
                    read_cells(path)

        def test_large_population_matches_scored_bytes_and_rejects_bad_controls(self):
            from types import SimpleNamespace
            runner = Runner(SimpleNamespace(server_cores="0-1", server_smt="", load_cores="2-3",
                            load_smt="", port=9090, memtier="never-executed-memtier"),
                            Path("/unused"), {}, mock.Mock())
            runner.children.start.return_value.wait.return_value = 0
            for op in ("GET", "MGET", "MSET", "MSETNX"):
                for size in (256, 1024):
                    cell = replace(self.cell, op=op, data_bytes=size)
                    for bad in (None, "size", "nx") if op == "MSETNX" else (None, "size"):
                        def answer(*parts):
                            if parts[0] == "DBSIZE":
                                return KEYS
                            if parts[0] == "STRLEN":
                                return 64 if bad == "size" else size
                            self.assertEqual(parts[0], "MSETNX")
                            self.assertEqual(len(parts), 17)
                            self.assertTrue(all(value == b"x" * size for value in parts[2::2]))
                            return 1 if bad == "nx" else 0
                        conn = mock.Mock()
                        conn.must.side_effect = answer
                        with self.subTest(op=op, size=size, bad=bad):
                            if bad:
                                with self.assertRaisesRegex(RuntimeError, "size differs|did not reject"):
                                    runner.populate(cell, "B", conn, Path("/unused"))
                            else:
                                evidence = runner.populate(cell, "B", conn, Path("/unused"))
                                self.assertEqual(evidence["data_bytes"], size)
                                if op == "MSETNX":
                                    self.assertEqual(evidence["msetnx_expected_reply"], 0)
                            argv = runner.children.start.call_args.args[0]
                            self.assertEqual(argv[argv.index("-d") + 1], str(size))
                            self.assertIn("--key-pattern=P:P", argv)
                            self.assertIn("--ratio=1:0", argv)
                            self.assertFalse(any(arg.startswith("--command=") for arg in argv))

        def test_tail_instrument_geometry_and_warmup(self):
            from abba_workloads import LONG_KEYS, LONG_BYTES
            from abba_simple import threshold_for
            cells = read_cells(ROOT / "tests/headline_cells.txt")
            warmup = cells[0]
            measured = next(c for c in cells if c.id == "t01")
            self.assertEqual(warmup.id, "t00")
            self.assertEqual(replace(warmup, id="t01"), measured)
            self.assertEqual(LONG_KEYS * LONG_BYTES, 16 * 1024 ** 3)
            self.assertEqual(selected_cells(cells, "smoke")[0].id, "t00")
            for cell in cells:
                if cell.op != "REORDER":
                    self.assertNotIn("--rate-limiting=1400", workload_arguments(cell))
                    continue
                self.assertEqual(cell.instances, 16)
                self.assertIn("--rate-limiting=1400", workload_arguments(cell))
                self.assertIn("--key-maximum=65536", workload_arguments(cell))
                self.assertIsNone(threshold_for(cell_receipt(cell)))
            self.assertEqual(replace(measured, instances=0).instances, 16)
            self.assertEqual(replace(measured, instances=8).instances, 8)
            pins = load_measurements()["load_floors"]
            for ident in ("t01", "t02", "t03", "t04"):
                self.assertEqual(pins[ident]["instances"], 16)
                self.assertEqual(pins[ident]["shape"]["mix"], "8:2")

        def test_missing_workload_or_scheduler_engagement_is_red(self):
            cell = replace(self.cell, op="REORDER", score="p999", mix="95:5", reorder=1)
            before = {"cmdstat_get": "calls=10", "cmdstat_bitcount": "calls=10"}
            after = {"cmdstat_get": "calls=100", "cmdstat_bitcount": "calls=20"}
            mode = {"reorder_permuted_runs": "0"}
            retired = {"reorder": "0", "reorder_retired": "1"}
            evidence = require_workload_witness(cell, before, after, retired, retired)
            self.assertEqual(evidence["reorder_witness"], "retired, no-op")
            for missing in ("cmdstat_get", "cmdstat_bitcount"):
                with self.assertRaisesRegex(RuntimeError, "did not execute"):
                    require_workload_witness(cell, before, {**after, missing: before[missing]}, retired, retired)
            for broken in ({"reorder": "0"}, {**retired, "reorder": "1"}, {**retired, **mode}):
                with self.assertRaises(RuntimeError):
                    require_workload_witness(cell, before, after, broken, broken)
            with self.assertRaisesRegex(RuntimeError, "BITCOUNT did not execute"):
                require_workload_witness(cell, before, {**after, "cmdstat_bitcount": "calls=10"}, mode, mode)
            with self.assertRaisesRegex(RuntimeError, "permutation witness"):
                require_workload_witness(cell, before, after, mode, mode)
            evidence = require_workload_witness(cell, before, after, mode, {"reorder_permuted_runs": "1"})
            self.assertEqual(evidence["BITCOUNT"]["calls"], 10)
            with self.assertRaisesRegex(RuntimeError, "permutation witness"):
                require_workload_witness(replace(cell, reorder=0), before, after, mode,
                                         {"reorder_permuted_runs": "1"})
            control = dict(verdict='PASS', mode=cell.mode, controls=[0, 1])
            evidence = require_workload_witness(cell, before, after, {}, {}, control)
            self.assertEqual(evidence['legacy_reorder_control'], control)
            for rejected in (None, {**control, 'verdict': 'FAIL'},
                             {**control, 'mode': '2s' if cell.mode == '1s' else '1s'},
                             {**control, 'controls': [1]}):
                with self.subTest(control=rejected), self.assertRaisesRegex(RuntimeError, 'live legacy'):
                    require_workload_witness(cell, before, after, {}, {}, rejected)
            # A fallback cannot excuse an available counter which failed to advance,
            # a disappearing counter, or a workload command that was never executed.
            for start, end in ((mode, mode), (mode, {}), ({}, mode)):
                with self.assertRaises(RuntimeError):
                    require_workload_witness(cell, before, after, start, end, control)
            with self.assertRaisesRegex(RuntimeError, 'BITCOUNT did not execute'):
                require_workload_witness(cell, before, {**after, 'cmdstat_bitcount': 'calls=10'}, {}, {}, control)

        def test_armed_zero_permutations_need_directed_control_and_live_batches(self):
            cell = replace(self.cell, mode='1s', op='REORDER', read_local=1, reorder=1)
            before = {'cmdstat_get': 'calls=10', 'cmdstat_bitcount': 'calls=10'}
            after = {'cmdstat_get': 'calls=100', 'cmdstat_bitcount': 'calls=20'}
            mode = dict(reorder='1', read_local='1', reorder_shadow='1',
                        reorder_permuted_runs='0', reorder_batches='10')
            end = {**mode, 'reorder_batches': '20'}
            control = dict(verdict='PASS', mode='1s', read_local=1, controls=[0, 1],
                           on_counter_delta=1, binary_sha256='a' * 64, artifact_sha256='b' * 64)
            def witness(c=cell, b=before, a=after, start=mode, finish=end, proof=control):
                return require_workload_witness(c, b, a, start, finish, read_local_control=proof)
            evidence = witness()
            self.assertEqual(evidence['reorder_permuted_runs'], 0)
            self.assertIn('unobserved', evidence['reorder_witness'])
            self.assertEqual(evidence['reorder_batches'], 10)
            for field, value in (('verdict', 'FAIL'), ('mode', '2s'), ('read_local', 0),
                                 ('controls', [1]), ('on_counter_delta', 0),
                                 ('binary_sha256', ''), ('artifact_sha256', '')):
                with self.subTest(field=field), self.assertRaisesRegex(RuntimeError, 'OFF/ON control required'):
                    witness(proof={**control, field: value})
            with self.assertRaisesRegex(RuntimeError, 'OFF/ON control required'):
                witness(proof=None)
            for field, value in (('mode', '2s'), ('read_local', 0)):
                with self.assertRaises(RuntimeError): witness(c=replace(cell, **{field: value}))
            for field in ('reorder', 'read_local', 'reorder_shadow'):
                with self.assertRaises(RuntimeError): witness(finish={**end, field: '0'})
            for batches in ('10', '9'):
                with self.assertRaisesRegex(RuntimeError, 'batches did not progress'):
                    witness(finish={**end, 'reorder_batches': batches})
            with self.assertRaisesRegex(RuntimeError, 'BITCOUNT did not execute'):
                witness(a={**after, 'cmdstat_bitcount': 'calls=10'})
            with self.assertRaisesRegex(RuntimeError, 'permutation witness'):
                witness(start={**mode, 'reorder_permuted_runs': '1'})
            with self.assertRaisesRegex(RuntimeError, 'unavailable'):
                witness(finish={k: v for k, v in end.items() if k != 'reorder_permuted_runs'})

        @staticmethod
        def accounting_document(counts, reported=None):
            import base64
            import struct
            import zlib
            # A real decodable one-bin HDR, with the producer count controlled
            # separately. The saved producer fixture below independently tests
            # the decoder; these controls test accounting, not percentile shape.
            stats = {"Runtime": {"Interrupted": "false"}}
            for name, count in counts.items():
                number, payload = count << 1, bytearray()
                while number >= 128:
                    payload.append((number & 127) | 128)
                    number >>= 7
                payload.append(number)
                body = struct.pack(">IIiiQQd", 0x1c849303, len(payload), 0, 3, 1, 1000000, 1.0) + payload
                compressed = zlib.compress(body)
                encoded = base64.b64encode(struct.pack(">II", 0x1c849304, len(compressed)) + compressed).decode()
                stats[name.capitalize() + "s"] = {"Count": (reported or counts)[name],
                    "Percentile Latencies": {"p99.90": 0.0, "Histogram log format": {"Compressed Histogram": encoded}}}
            stats["Totals"] = {"Count": sum((reported or counts).values()), "Ops/sec": 1000,
                               "Latency": 1, "Connection Errors": 0, "Connection Errors/sec": 0}
            return {"ALL STATS": stats}

        def test_whole_run_counts_use_logical_multikey_units_and_exact_hdr(self):
            cell = replace(self.cell, op="MIX8", depth=8, conns=2, mix="18:14")
            document = self.accounting_document({"MGET": 18000, "MSET": 14000},
                                                 {"MGET": 17993, "MSET": 14009})
            producer = memtier_workload_counts(cell, document, 2)
            self.assertEqual(producer["count_hdr_absolute_difference"], 16)
            before = {"cmdstat_mget": "calls=100", "cmdstat_mset": "calls=200", "cmdstat_info": "calls=10"}
            after = {"cmdstat_mget": "calls=18100", "cmdstat_mset": "calls=14200", "cmdstat_info": "calls=9999"}
            witness = require_workload_accounting(cell, before, after, [producer])
            self.assertEqual(witness["commands"]["MGET"]["server_calls"], 18000)  # not eight keys per op
            with self.assertRaisesRegex(RuntimeError, "connections differ"):
                require_workload_accounting(replace(cell, conns=4), before, after, [producer])
            for count in (18099, 18101, 100, 36100, 144100):
                with self.subTest(count=count), self.assertRaisesRegex(RuntimeError, "accounting mismatch"):
                    require_workload_accounting(cell, before, {**after, "cmdstat_mget": f"calls={count}"}, [producer])
            # The bound applies to the SUM of both errors, not independently to
            # every command; one command cannot hide the other's discrepancy.
            too_far = self.accounting_document({"MGET": 18000, "MSET": 14000},
                                               {"MGET": 17992, "MSET": 14009})
            with self.assertRaisesRegex(RuntimeError, "17 exceeds finite outstanding bound 16"):
                memtier_workload_counts(cell, too_far, 2)

        def test_count_hdr_tail_validation_uses_the_same_finite_bound(self):
            from abba_workloads import command_histogram
            for difference in (-16, 16):
                doc = self.accounting_document({"GET": 5000}, {"GET": 5000 + difference})
                self.assertEqual(sum(command_histogram(doc, "GET", count_bound=16).values()), 5000)
                with self.assertRaisesRegex(ValueError, "exceeds outstanding bound"):
                    command_histogram(doc, "GET", count_bound=15)
                with self.assertRaises(ValueError):
                    command_histogram(doc, "GET")

        def test_accounting_rejects_interrupted_errors_unknown_and_missing_commands(self):
            import copy
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                path = Path(tmp) / "load.json"
                base = self.accounting_document({"GET": 5000})
                bad = []
                item = copy.deepcopy(base)
                item["ALL STATS"]["Runtime"]["Interrupted"] = "true"
                bad.append(item)
                item = copy.deepcopy(base)
                item["ALL STATS"]["Totals"]["Connection Errors"] = 1
                bad.append(item)
                item = copy.deepcopy(base)
                del item["ALL STATS"]["Totals"]["Connection Errors"]
                bad.append(item)
                item = copy.deepcopy(base)
                item["ALL STATS"]["Sets"] = {"Count": 1}
                bad.append(item)
                item = copy.deepcopy(base)
                item["ALL STATS"]["Totals"]["Count"] += 1
                bad.append(item)
                item = copy.deepcopy(base)
                del item["ALL STATS"]["Gets"]
                bad.append(item)
                for i, document in enumerate(bad):
                    with self.subTest(case=i), self.assertRaises((RuntimeError, KeyError)):
                        path.write_text(json.dumps(document))
                        memtier_totals(path, self.cell, 2)
                path.write_text(json.dumps(base))
                self.assertEqual(memtier_totals(path, self.cell, 2)["reported_counts"], {"GET": 5000})

        def test_generator_cpu_endpoints_preserve_identity_seconds_and_worker_normalization(self):
            from types import SimpleNamespace
            process = SimpleNamespace(pid=321, poll=lambda: None)
            def stat(user, system):
                fields = ["0"] * 22
                for index, value in ((0, "R"), (11, user), (12, system), (17, 17), (19, 9876)):
                    fields[index] = str(value)
                return "321 (memtier ) name) " + " ".join(fields)
            with (mock.patch.object(Path, "read_text", side_effect=[stat(100, 20), stat(30100, 420)]),
                  mock.patch.object(os, "sysconf", return_value=100),
                  mock.patch.object(time, "monotonic", side_effect=[10, 10.002, 30, 30.002])):
                before, after = generator_cpu_endpoint(process), generator_cpu_endpoint(process)
            self.assertEqual(before["start_time_ticks"], 9876)
            self.assertEqual(before["observed_process_threads"], 17)
            self.assertEqual(before["cpu_seconds"], 1.2)
            self.assertIn("memtier ) name", before["raw_stat"])
            result = generator_cpu_between(before, after, 16, 10.01, 29.99)
            self.assertEqual(result["user_seconds_delta"], 300)
            self.assertEqual(result["system_seconds_delta"], 4)
            self.assertAlmostEqual(result["endpoint_window_seconds"], 20)
            self.assertAlmostEqual(result["cpu_pct_per_configured_worker"], 95)
            self.assertLess(result["before_offset_from_central_start_seconds"], 0)
            self.assertGreater(result["after_offset_from_central_end_seconds"], 0)
            # Zero CPU is valid diagnostic evidence; coordinator overhead is never clamped.
            idle = {**after, "user_ticks": before["user_ticks"], "system_ticks": before["system_ticks"]}
            self.assertEqual(generator_cpu_between(before, idle, 16, 10.01, 29.99)["cpu_seconds_delta"], 0)
            self.assertGreater(generator_cpu_between(before, after, 4, 10.01, 29.99)["cpu_pct_per_configured_worker"], 100)
            for changed in ({"pid": 322}, {"start_time_ticks": 9877}, {"clock_ticks_per_second": 1000},
                            {"user_ticks": 99}, {"system_ticks": 19}):
                with self.subTest(changed=changed), self.assertRaises(RuntimeError):
                    generator_cpu_between(before, {**after, **changed}, 16, 10.01, 29.99)
            with self.assertRaisesRegex(RuntimeError, "sampling bounds"):
                generator_cpu_between(before, after, 16, 10, 31)

        def test_generator_cpu_endpoint_rejects_exit_missing_and_malformed_proc(self):
            from types import SimpleNamespace
            process = SimpleNamespace(pid=321, poll=mock.Mock(return_value=0))
            with mock.patch.object(Path, "read_text") as read, self.assertRaisesRegex(RuntimeError, "exited before"):
                generator_cpu_endpoint(process)
            read.assert_not_called()
            process.poll = mock.Mock(return_value=None)
            with (mock.patch.object(Path, "read_text", side_effect=FileNotFoundError()),
                  self.assertRaisesRegex(RuntimeError, "unavailable")):
                generator_cpu_endpoint(process)
            with (mock.patch.object(Path, "read_text", return_value="missing fields"),
                  self.assertRaisesRegex(RuntimeError, "malformed")):
                generator_cpu_endpoint(process)
            fields = ["0"] * 22
            fields[0], fields[17], fields[19] = "R", "1", "9876"
            raw = "321 (memtier) " + " ".join(fields)
            process.poll = mock.Mock(side_effect=[None, 0])
            with (mock.patch.object(Path, "read_text", return_value=raw),
                  self.assertRaisesRegex(RuntimeError, "exited during")):
                generator_cpu_endpoint(process)

        def test_real_measure_brackets_all_generators_and_rejects_counter_mutants(self):
            from types import SimpleNamespace
            # Exercise Runner.measure itself, including argv production, generator
            # waits, JSON parsing, both endpoint reads and failure artifacts. Only
            # process/network/time boundaries are fake; the accounting is real.
            cases = [(value, 0, 0) for value in (0, -1, 10000, "cpu-reset", "cpu-exit")] + [
                    (0, value, 0) for value in ("on", "begin-fail", "finish-fail", "close-fail")] + [
                    (0, "on", value) for value in ("fixed", "floating", "setup-fail", "warmup-fail",
                                                  "before-fail", "finish-fail", "lifetime-fail")]
            for corruption, profile_mode, affinity_mode in cases:
                with self.subTest(corruption=corruption, profile=profile_mode, affinity=affinity_mode), tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                    directory, events, generators = Path(tmp), [], []
                    stopped, profiles = [], []
                    phase = {"window": 0, "finished": 0}
                    srv = SimpleNamespace(pid=123, poll=lambda: None)
                    def start(argv, log, cwd):
                        if "--protocol=redis" not in argv:
                            return srv
                        events.append("start")
                        path = Path(next(arg.split("=", 1)[1] for arg in argv if arg.startswith("--json-out-file=")))
                        requested = int(next(arg.split("=", 1)[1] for arg in argv if arg.startswith("--test-time=")))
                        self.assertEqual(requested, 33 if affinity_mode else 28)
                        document = self.accounting_document({"GET": 5000})
                        document["ALL STATS"]["Runtime"].update({"Time unit": "MILLISECONDS", "Start time": 1000,
                            "Finish time": 1000 + requested * 1000, "Total duration": requested * 1000})
                        path.write_text(json.dumps(document))
                        def wait(timeout):
                            phase["finished"] += 1
                            events.append("finish")
                            return 0
                        process = SimpleNamespace(pid=124 + len(generators), poll=lambda: None, wait=wait)
                        generators.append(process)
                        return process
                    children = SimpleNamespace(start=start, stop=lambda process: stopped.append(process.pid))
                    conn = SimpleNamespace(must=lambda *args: [args[-1].encode(), b"1"], close=lambda: None)
                    def snapshot(_conn, section):
                        if section == "server":
                            return {"process_id": "123", "read_local": str(cell.read_local)}
                        if section == "clients":
                            return {"connected_clients": "1" if not generators or phase["finished"] == 2 else "5"}
                        if section == "commandstats":
                            events.append(("commandstats", len(generators), phase["finished"]))
                            count = (10100 + corruption if phase["finished"] == 2 else
                                     6100 if phase["window"] == 2 else 2100 if phase["window"] else 100)
                            return {"cmdstat_get": f"calls={count}", "cmdstat_info": "calls=99"}
                        self.assertEqual(section, "stats")
                        return {"total_commands_processed": "6101" if phase["window"] == 2 else "2100",
                                "keyspace_misses": "0"}
                    def endpoint(process):
                        events.append(("generator-cpu", phase["window"], process.pid))
                        if corruption == "cpu-exit" and phase["window"] == 2:
                            raise RuntimeError("load generator exited during CPU endpoint")
                        now = time.monotonic()
                        user = (0 if corruption == "cpu-reset" else 200) if phase["window"] == 2 else 100
                        return dict(pid=process.pid, start_time_ticks=1000 + process.pid,
                                    clock_ticks_per_second=100, user_ticks=user, system_ticks=0,
                                    read_started_monotonic=now, read_finished_monotonic=now)
                    def sleep(seconds):
                        self.assertIn(seconds, (WARMUP, WINDOW))
                        phase["window"] += 1
                    cell = replace(self.cell, conns=4)
                    args = SimpleNamespace(server_cores="0-1", server_smt="", load_cores="2-3", load_smt="",
                                           port=9090, memtier="never-executed-memtier")
                    runner = Runner(args, directory, {"A": Path("never-executed-server")}, children)
                    preparatory_proof = {"fixture": "retain the exact pre-window proof in raw evidence"}
                    runner.read_local_reorder_control = mock.Mock(return_value=preparatory_proof)
                    class Affinity:
                        def __init__(inner, folder):
                            inner.record = {"status": "INCOMPLETE", "normal_gate_eligible": False}
                        def begin(inner, loads, layout, first, lifetime):
                            self.assertEqual(loads, generators)
                            self.assertEqual(phase["window"], 0)
                            self.assertEqual(lifetime, 33)
                            self.assertEqual(sum(p["threads"] * p["clients"] for p in layout), 4)
                            events.append("affinity-setup")
                            if affinity_mode == "setup-fail":
                                raise RuntimeError("affinity injected setup failure")
                        def verify(inner, stage):
                            self.assertEqual(phase["window"], 1)
                            events.append(stage)
                            if (affinity_mode == "warmup-fail" and stage == "after-fresh-warmup" or
                                    affinity_mode == "before-fail" and stage == "before-central-window"):
                                raise RuntimeError("affinity injected mask failure")
                            if affinity_mode == "lifetime-fail" and stage == "before-central-window":
                                # Move only the actual central-start observation past its
                                # budget; the real Runner must reject before WINDOW sleep.
                                real_clock = time.monotonic
                                delayed_clock = mock.patch.object(time, "monotonic", side_effect=lambda: real_clock() + 20)
                                delayed_clock.start()
                                self.addCleanup(delayed_clock.stop)
                                inner.delayed_clock = delayed_clock
                        def finish(inner):
                            self.assertEqual(phase["window"], 2)
                            events.append("affinity-finish")
                            if affinity_mode == "finish-fail":
                                raise RuntimeError("affinity injected end failure")
                            inner.record["status"] = "COMPLETE"
                        def fail(inner, error):
                            inner.record.update(status="INVALID", error=str(error))
                            if hasattr(inner, "delayed_clock"):
                                inner.delayed_clock.stop()
                    self.assertIsNone(runner.worker_affinity_factory)
                    self.assertEqual(runner.load_startup_seconds, 0)
                    if affinity_mode:
                        runner.load_startup_seconds = 5
                    if affinity_mode and affinity_mode != "floating":
                        runner.worker_affinity_factory = Affinity
                    class Profile:
                        def __init__(inner, folder):
                            profiles.append(inner)
                            inner.record = {"status": "INCOMPLETE", "normal_gate_eligible": False}
                        def begin(inner, server, loads):
                            self.assertIs(server, srv)
                            self.assertEqual(loads, generators)
                            self.assertEqual(phase["window"], 1)
                            inner.before = time.monotonic()
                            if profile_mode == "begin-fail":
                                raise RuntimeError("profile injected begin failure")
                        def finish(inner, first, last, count):
                            self.assertEqual(phase["window"], 2)
                            self.assertLessEqual(inner.before, first)
                            self.assertLess(first, last)
                            self.assertLessEqual(last, time.monotonic())
                            self.assertEqual(count, 4000)
                            if profile_mode == "finish-fail":
                                raise RuntimeError("profile injected finish failure")
                            inner.record["status"] = "COMPLETE"
                        def fail(inner, error):
                            inner.record.update(status="INVALID", error=str(error))
                        def close(inner):
                            if profile_mode == "close-fail":
                                raise RuntimeError("profile injected close failure")
                    self.assertIsNone(runner.profile_factory)
                    if profile_mode:
                        runner.profile_factory = Profile
                    lb = SimpleNamespace(threads={i: {"role": "fused", "busy": 10, "idle": 0} for i in (0, 1)})
                    with mock.patch.multiple(__name__, require_unbound_port=mock.Mock(), Conn=mock.Mock(return_value=conn),
                            info=mock.Mock(side_effect=snapshot), lb_snapshot=mock.Mock(return_value=lb),
                            cpu_seconds=mock.Mock(return_value=0), generator_cpu_endpoint=mock.Mock(side_effect=endpoint),
                            busy_between=mock.Mock(return_value=(99, {})),
                            busy_deltas=mock.Mock(return_value={}), productive_saturation=mock.Mock(return_value={}),
                            bottleneck_saturation=mock.Mock(return_value=saturation_record(threads=2)),
                            require_saturation_window=mock.Mock(return_value={"score_pct": 99.9})), \
                         mock.patch.object(runner, "populate", return_value=None), \
                         mock.patch.object(time, "sleep", side_effect=sleep), contextlib.redirect_stdout(io.StringIO()):
                        if affinity_mode not in (0, "fixed", "floating"):
                            with self.assertRaisesRegex(RuntimeError, "affinity injected|insufficient diagnostic load lifetime"):
                                runner.measure(cell, "A", 1, 2, {})
                        elif profile_mode not in (0, "on"):
                            with self.assertRaisesRegex(RuntimeError, "profile injected"):
                                runner.measure(cell, "A", 1, 2, {})
                        elif isinstance(corruption, str):
                            with self.assertRaisesRegex(RuntimeError, "CPU counter reset|exited during CPU endpoint"):
                                runner.measure(cell, "A", 1, 2, {})
                        elif corruption:
                            with self.assertRaisesRegex(RuntimeError, "accounting mismatch"):
                                runner.measure(cell, "A", 1, 2, {})
                        else:
                            result = runner.measure(cell, "A", 1, 2, {})
                            self.assertEqual(result["commands"], 4000)
                            self.assertEqual(result["whole_run_accounting"]["commands"]["GET"]["server_calls"], 10000)
                    self.assertEqual(events[0], ("commandstats", 0, 0))
                    retained = json.loads((directory / cell.id / "n2-1-A/measurement.json").read_text())
                    if retained["complete"]:
                        self.assertEqual(retained["workload_raw"]["read_local_control"], preparatory_proof)
                    self.assertEqual(retained["complete"], not bool(corruption) and profile_mode in (0, "on") and
                                     affinity_mode in (0, "fixed", "floating"))
                    self.assertEqual(stopped, [124, 125, 123])
                    if affinity_mode:
                        self.assertEqual(retained["load_timing"]["requested_lifetime_seconds"], 33)
                        if affinity_mode in ("fixed", "floating"):
                            self.assertEqual(retained["full_histogram_runtime"]["requested_seconds"], 33)
                            self.assertEqual([row["duration_seconds"] for row in retained["full_histogram_runtime"]["processes"]], [33, 33])
                            self.assertEqual(retained["full_histogram_runtime"]["includes_startup_sigstop"], affinity_mode == "fixed")
                            self.assertFalse(retained["full_histogram_runtime"]["latency_scoring_eligible"])
                        if affinity_mode != "floating":
                            self.assertEqual(retained["load_worker_affinity"]["status"], "COMPLETE" if affinity_mode == "fixed" else "INVALID")
                            if affinity_mode != "setup-fail":
                                self.assertLess(events.index("affinity-setup"), events.index("after-fresh-warmup"))
                        if affinity_mode not in ("fixed", "floating"):
                            self.assertEqual(phase["window"], 2 if affinity_mode == "finish-fail" else 0 if affinity_mode == "setup-fail" else 1)
                            continue
                    if profile_mode:
                        self.assertEqual(len(profiles), 1)
                        self.assertEqual(retained["cpu_profile"]["status"], "COMPLETE" if profile_mode == "on" else "INVALID")
                        self.assertFalse(retained["cpu_profile"]["normal_gate_eligible"])
                    else:
                        self.assertEqual(profiles, [])
                        self.assertNotIn("cpu_profile", retained)
                    if profile_mode not in (0, "on"):
                        continue
                    cpu = retained["generator_cpu"]
                    self.assertFalse(cpu["decision_input"])
                    self.assertEqual(cpu["generator_headroom"], "UNPROVEN")
                    self.assertEqual([row["pid"] for row in cpu["processes"]], [124, 125])
                    self.assertTrue(all("before" in row for row in cpu["processes"]))
                    if isinstance(corruption, str):
                        self.assertEqual(cpu["status"], "INVALID")
                        self.assertTrue(all("cpu_pct_per_configured_worker" not in row for row in cpu["processes"]))
                        self.assertNotIn("whole_run_commandstats_after", retained)
                    else:
                        self.assertEqual(events[-1], ("commandstats", 2, 2))
                        self.assertIn("whole_run_commandstats_after", retained)
                        self.assertEqual(len(retained["memtier"]), 2)
                        self.assertEqual(cpu["status"], "COMPLETE")
                        self.assertEqual([event for event in events if isinstance(event, tuple) and event[0] == "generator-cpu"],
                                         [("generator-cpu", 1, 124), ("generator-cpu", 1, 125),
                                          ("generator-cpu", 2, 124), ("generator-cpu", 2, 125)])
                        for row in cpu["processes"]:
                            self.assertLessEqual(row["before"]["read_finished_monotonic"], cpu["central_start_monotonic"])
                            self.assertGreaterEqual(row["after"]["read_started_monotonic"], cpu["central_end_monotonic"])
                            self.assertEqual(row["cpu_seconds_delta"], 1)

        def test_real_runner_checks_effective_read_local_before_population(self):
            from types import SimpleNamespace
            # The mock CONFIG endpoint faithfully echoes the requested knob,
            # including inert legacy boots. Removing the INFO check reaches the
            # population tripwire and makes every mismatched/missing case fail.
            cases = ((0, "0", True), (1, "1", True), (1, "0", False), (0, "1", False),
                     (0, None, False), (1, None, False), (1, "", False),
                     (1, "01", False), (1, "2", False), (1, 1, False), (1, True, False))
            for mode, op in ((mode, op) for mode in ("1s", "2s") for op in ("GET", "SET", "MSET")):
                for arm in ("A", "B"):
                    for requested, effective, matches in cases:
                        with self.subTest(mode=mode, op=op, arm=arm, requested=requested, effective=effective), \
                             tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                            folder = Path(tmp)
                            cell = replace(self.cell, mode=mode, op=op, read_local=requested)
                            knobs = {"thread-mode": mode, "read-local": requested}
                            configured = {"atomic": cell.atomic, "databases": 1, **knobs}
                            identity = {"process_id": "123"}
                            if effective is not None:
                                identity["read_local"] = effective
                            conn = SimpleNamespace(close=mock.Mock(), must=mock.Mock(
                                side_effect=lambda *args: [args[-1].encode(), str(configured[args[-1]]).encode()]))
                            srv = SimpleNamespace(pid=123, poll=lambda: None)
                            children = SimpleNamespace(start=mock.Mock(return_value=srv), stop=mock.Mock())
                            args = SimpleNamespace(server_cores="0-7", server_smt="", load_cores="8-15",
                                                   load_smt="", port=9090)
                            runner = Runner(args, folder, {arm: Path("never-executed-server")}, children)
                            population = mock.Mock(side_effect=RuntimeError("population boundary reached"))
                            with mock.patch.multiple(__name__, require_unbound_port=mock.Mock(),
                                    Conn=mock.Mock(return_value=conn), info=mock.Mock(return_value=identity),
                                    measured_ratio=mock.Mock(return_value="4:4")), \
                                 mock.patch.object(runner, "populate", population), \
                                 contextlib.redirect_stdout(io.StringIO()):
                                error = ("population boundary reached" if matches else
                                         "effective read_local" if effective in ("0", "1") else
                                         "valid effective INFO SERVER read_local")
                                with self.assertRaisesRegex(RuntimeError, error):
                                    runner.measure(cell, arm, 1, 1, knobs)
                            if matches:
                                population.assert_called_once_with(cell, arm, conn, folder / cell.id / f"n1-1-{arm}")
                            else:
                                population.assert_not_called()
                            children.start.assert_called_once()  # No population or load child.
                            children.stop.assert_called_once_with(srv)
                            conn.close.assert_called_once()
                            retained = json.loads((folder / cell.id / f"n1-1-{arm}/measurement.json").read_text())
                            self.assertEqual(retained["boot_info"], identity)
                            self.assertFalse(retained["complete"])
                            self.assertNotIn("populate_seconds", retained)
                            self.assertNotIn("load_argv", retained)

        def test_legacy_control_requires_both_live_verdicts_and_caches_only_success(self):
            from types import SimpleNamespace
            import legacy_reorder_witness
            cell = replace(self.cell, op='REORDER', mode='1s')
            with tempfile.TemporaryDirectory() as tmp:
                folder = Path(tmp)
                binary = folder / 'binary'
                binary.write_bytes(b'exact legacy bytes')
                runner = Runner(SimpleNamespace(server_cores='0-7', server_smt='',
                    load_cores='8-15', load_smt='', port=9090), folder, {'A': binary, 'B': binary}, None)
                self.assertIsNone(runner.legacy_reorder_control(cell, 'B', {'x-ex-sched': 1}))
                self.assertIsNone(runner.legacy_reorder_control(cell, 'A', {'reorder': 1}))
                calls = []
                def run(args, exact_binary, out, mode, reorder):
                    calls.append(reorder)
                    out.mkdir(parents=True, exist_ok=False)
                    return dict(verdict='PASS' if reorder == 0 else 'FAIL', reason='never permuted')
                with mock.patch.object(legacy_reorder_witness, 'run_control', side_effect=run):
                    with self.assertRaisesRegex(RuntimeError, 'reorder=1 control failed'):
                        runner.legacy_reorder_control(cell, 'A', {'x-ex-sched': 1})
                self.assertEqual(calls, [0, 1])
                self.assertEqual(runner.legacy_reorder_controls, {})
                with self.assertRaisesRegex(RuntimeError, 'reorder=1 control failed'):
                    runner.legacy_reorder_control(cell, 'A', {'x-ex-sched': 1})
                self.assertEqual(calls, [0, 1], 'failed engagement controls were retried into green')

        def test_read_local_control_binds_bytes_mode_and_both_arms(self):
            from types import SimpleNamespace
            import legacy_reorder_witness
            cell = replace(self.cell, mode='1s', op='REORDER', read_local=1, reorder=1)
            for broken in (None, 'off-inverts', 'on-inert', 'on-counter-missing', 'unreached'):
                with self.subTest(broken=broken), tempfile.TemporaryDirectory() as tmp:
                    folder = Path(tmp)
                    binary = folder / 'binary'
                    binary.write_bytes(b'exact current bytes')
                    runner = Runner(SimpleNamespace(server_cores='112-119', server_smt='',
                        load_cores='120-127', load_smt='', port=9090), folder, {'A': binary, 'B': binary}, None)
                    calls = []
                    def run(args, exact_binary, out, mode, reorder):
                        self.assertEqual(args.read_local, 1)
                        self.assertEqual(exact_binary, binary)
                        self.assertEqual(mode, '1s')
                        calls.append(reorder)
                        row = dict(verdict='PASS', armed_attempts=1, inversions=reorder,
                                   preparatory_counter_delta=reorder)
                        if broken == 'off-inverts' and not reorder: row['inversions'] = 1
                        if broken == 'on-inert' and reorder: row['inversions'] = 0
                        if broken == 'on-counter-missing' and reorder: row['preparatory_counter_delta'] = None
                        if broken == 'unreached': row['armed_attempts'] = 0
                        out.mkdir(parents=True)
                        return row
                    with mock.patch.object(legacy_reorder_witness, 'run_control', side_effect=run):
                        for arm in ('A', 'B'):
                            if broken:
                                with self.assertRaisesRegex(RuntimeError, 'control failed'):
                                    runner.read_local_reorder_control(cell, arm, {'reorder': 1})
                            else:
                                proof = runner.read_local_reorder_control(cell, arm, {'reorder': 1})
                                self.assertEqual(proof['binary_sha256'], sha256(binary))
                                self.assertEqual(proof['on_counter_delta'], 1)
                                self.assertEqual(proof['artifact_sha256'], sha256(folder / proof['artifact']))
                        self.assertEqual(calls, [0] if broken in ('off-inverts', 'unreached') else [0, 1])
                        if broken: self.assertFalse(runner.legacy_reorder_controls)
                    for other in (replace(cell, read_local=0), replace(cell, reorder=0),
                                  replace(cell, mode='2s'), replace(cell, op='GET')):
                        self.assertIsNone(runner.read_local_reorder_control(other, 'A', {'reorder': 1}))

        def test_long_tail_cannot_regress_behind_short_tail_improvement(self):
            cell = replace(self.cell, op="REORDER", score="p999", mix="95:5", instances=1)
            round_ = self.round([100] * 4)
            for run in round_["runs"]:
                run["p999_ms"] = 2 if run["arm"] == "A" else 1
                run["long_p999_ms"] = 2 if run["arm"] == "A" else 3
            result = assess(cell, [round_])
            self.assertEqual(result["verdict"], "FAIL")
            self.assertIn("long-command p99.9 regression exceeds measured reference spread", result["reasons"])
            # p999 cells are saturation-EXEMPT (their blocker mix idles the server by design and
            # their verdict is a latency), but the exemption touches only the occupancy floor --
            # the long-tail regression above still fails, which is the point of this test.
            self.assertTrue(result["saturation_exempt"])

        def test_hdr_decoder_matches_recorded_memtier_output_and_rejects_corruption(self):
            from abba_workloads import decode_histogram, percentile
            # Actual memtier GET HDR from the 2026-09-10 h01/n4-1-A artifact.
            # Producer p99.90=1.575ms; this fixture is independent of our encoder.
            encoded = (
                'HISTFAAAA3d4nC2IbWxaZRhA+7wvhY4WuIxBK1m3qJlJY6axWaLR1I+pWzYzly7DzGxLdM50SY1xMXE/jMtkuNIrpRToHa3ISHdL'
                'KaO0q5Qh62iHV0oI61hDWiQUkZKWkqwiYkPpDTFmnh/nJGe3yiCpqcHHap6A/i//Pz37y6GaNwpPBg9xm9ChdwKgxFpunu8QM7sD'
                'LeRb5HnaBJMJ0HqRdRQXxjjetdr8NI+17jD/XG98IHAYiWpip+m6dHWzMXVbblE1k5m95bvP6O7tCxtb6KH9zP2XVvtfLv3YljO8'
                'zYwcufLH8egDBb10Wkd+HEl1UJHP1L9+mfZ8rSqqwDzeBxtzFvBvOSGlmoHEykMwOldANfsPGMPdKGQ2I8rvQt6ZWVRcnkc5dhnp'
                'E2uoPFlEyWAFLd6qorjyKo70d+GMphvbHvfghalevLrZi+lHRnyN1WNdTz92rPfhzY1unDeosJ/aRtX8OirlE8gTnEOV7Slk+96K'
                'QgESFf/ahNV0BpjhRxCZmwF3Zhyy41ZQb+shf1sNuceXq8FLpRtfqJnOXKmD1p9XRs95fefo0CeusU9nf7hgX+vM3LrIJr8y3/lG'
                '0/MdKP8mwdlngKJyANj7FiB/s4F9aQScG6PgsjjAPWQHOjoM4ewNsKcHYP66DmLDXRDsvRzLXSSXOsqhM36yPbN4WGVo0zgOxLee'
                '99/dx+r3uibkSqfMcUfirBDWP4WpJYHWJoiwDfNXBaZuAUsL6C2BNilkR0WloMgUIEy94uqY2FMQa5fF1JZ4+qY4PipevEekvcTG'
                'lCgWFiYHhJ6fBIPDDW5ffbTEn6zsoB7WxVd4iXVuleRah2uTUU71W87sAF4tINqHoiSy/Q5MCHQjUNABe0ndaT9t+bByZvFE8hil'
                'yLSX31s4YW7PnUwqgsepU9mzDoXv5LTCddh6JH1U826xzfma6dX5V6ZbvS9a93tbSk9faw43U0+ZpSU5JbNKtYRjp4ZgiIzIJZok'
                'GMmChJHSUr/U3WTcZZQxkpgkLrvSmJDlGgd3UY1UU1makLglKSJIMPKYvEIMiRKEsmGwjuUqeT7kQ2YUhTLEoAJJSMHRz33w0QcN'
                'p4Ty1tY9By88d5APasB75G/y3q9/AeoA8RDvAJ+PujDinEXAmQHEVcMEciAf9nEieKI2WJfllfgBbhbnwAO1r/8LDBOjCQ=='
            )
            histogram = decode_histogram(encoded)
            self.assertEqual(sum(histogram.values()), 165919453)
            self.assertEqual(percentile(histogram, 99.9), 1.575)
            for invalid in (encoded[:-8], "invalid", "AAAA"):
                with self.subTest(invalid=invalid[:10]), self.assertRaises(Exception):
                    decode_histogram(invalid)

        def test_histograms_merge_counts_instead_of_averaging_percentiles(self):
            documents = [{"short": {10: 100000}, "long": {20: 10000}},
                         {"short": {1000: 1000}, "long": {2000: 1000}}]
            with mock.patch("abba_workloads.command_histogram",
                            side_effect=lambda doc, name, **kw: doc["short" if name == "GET" else "long"]):
                tails = merged_tail(documents)
            self.assertEqual(tails["p999_ms"], 1)
            self.assertEqual(tails["long_p999_ms"], 2)
            self.assertEqual(tails["short_count"], 101000)

        def test_new_unmeasured_pins_search_instead_of_vetoing_the_tier(self):
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                out = Path(tmp) / "out"
                binary = Path(tmp) / "candidate"
                binary.write_bytes(b"test executable identity; never executed")
                binary.chmod(0o700)
                source = Path(tmp) / "unmeasured-cells"
                source.write_text("u01 | 1s | rl=1 | ov=0 | ro=1 | MGET | p8 | 512 | - | - | - | atomic=1 | score=rate | mix=- | smoke=1\n")
                # Exercise the missing-pin precondition even inside a two-CPU gate worker.
                # Synthetic placement is validated separately and never schedules real work here.
                with mock.patch.dict(os.environ, {}, clear=True), \
                     mock.patch.object(sys, "argv", ["abbagate.py", "--subset", "smoke", "--output", str(out),
                         "--candidate", str(binary),
                         "--cells", str(source), "--server-cores", "0-31", "--server-smt", "",
                         "--load-cores", "32-63", "--load-smt", ""]):
                    args = parse_args()
                # An unpinned cell no longer stops the run before the reference: it searches its
                # ladder. The run must SAY so, so an unpinned cell is visible and gets re-pinned
                # rather than silently costing every other cell its measurement.
                with mock.patch(__name__ + ".resolve_reference", side_effect=RuntimeError("reference reached")), \
                     mock.patch(__name__ + ".check_placement"), mock.patch.object(os, "sched_setaffinity"), \
                     mock.patch.dict(os.environ, {"GATE_QUIET_FILE": ""}), \
                     contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(main(args), 1)
                result = json.loads((out / "results.json").read_text())
                self.assertEqual(result["unpinned_cells"], ["u01"])
                self.assertIn("reference reached", str(result.get("reason")))

        def round(self, rates, n=1, busy=99.5, latency=None, mode="1s"):
            layout = load_layout(list(range(32, 128)) + list(range(160, 256)), n, self.cell.conns)
            return {"instances": n, "runs": [dict(arm=arm, rate=rate, busy_pct=busy,
                    saturation=saturation_record(mode, busy),
                    window_seconds=20, midpoint_monotonic=11,
                    complete=True, instances=n, load_layout=layout,
                    latency_ms=(latency or [1, 1, 1, 1])[i])
                    for i, (arm, rate) in enumerate(zip(ORDER, rates))]}

        def test_abba_cancels_linear_drift(self):
            p = paired(self.round([100, 100.1, 100.2, 100.3])["runs"])
            self.assertAlmostEqual(p["delta_pct"], 0)
            self.assertAlmostEqual(p["threshold_pct"], 100 * .3 / 100.15)
            self.assertGreater(p["pair_deltas_pct"][0], 0)
            self.assertLess(p["pair_deltas_pct"][1], 0)

        def test_null_resolution_records_equal_gain_and_loss_for_every_scored_metric(self):
            from abba_evidence import null_resolution
            for score, depth, metric in (("rate", 32, "rate"), ("latency", 1, "latency_ms"),
                                         ("p999", 32, "p999_ms"), ("p999", 32, "long_p999_ms")):
                cell = replace(self.cell, score=score, depth=depth,
                               op="REORDER" if score == "p999" else "GET")
                for error in (-1.01, -1., 0., 1., 1.01):
                    with self.subTest(metric=metric, error=error):
                        runs = [dict(arm=arm, rate=100., latency_ms=100., p999_ms=100., long_p999_ms=100.)
                                for arm in ORDER]
                        for run, value in zip(runs, (99.5, 100 + error, 100 + error, 100.5)):
                            run[metric] = value
                        # Cached summaries deliberately claim success and a huge
                        # allowance; only raw observations establish null resolution.
                        report = {"cells": [dict(cell=cell_receipt(cell), assessment={"verdict": "PASS", "threshold_pct": 99},
                                                 rounds=[dict(instances=4, runs=runs)])]}
                        # Owner ruling: a null MEASURES resolution, it does not fail on it. Both signs
                        # are recorded with their spreads; a comparison inherits them as floors.
                        checks = null_resolution(report)
                        scored = next(row for row in checks if row["metric"] == metric)
                        self.assertAlmostEqual(scored["absolute_delta_pct"], abs(error))
                        self.assertEqual(scored["reference_spread_pct"], 1.)
                        self.assertEqual(scored["candidate_spread_pct"], 0.)
                        self.assertEqual(scored["within_reference_spread"], abs(error) <= 1)
                        self.assertEqual(len(checks), 2 if score == "p999" else 1)

        def test_comparison_inherits_the_null_floor_and_can_still_fail(self):
            cell = replace(self.cell, score="rate", instances=4)   # pinned: one rung is a measurement
            control = {"null_control": {"resolution": [dict(cell=cell.id, instances=4, metric="rate",
                delta_pct=-1., absolute_delta_pct=1., reference_spread_pct=.3, candidate_spread_pct=2.5,
                within_reference_spread=False)]}}
            bounds = resolution_bounds(control, cell.id)
            self.assertEqual(bounds, {"rate": {"spread": 2.5, "abs_delta": 1.}})
            # A 0.8% loss against a reference that repeats to 0.3%: the flat rule calls it a
            # regression; the null proved the instrument itself drifts 1.0% on identical bytes.
            drift = [self.round([100.15, 99.2, 99.2, 99.85], n=4)]
            self.assertEqual(assess(cell, drift)["verdict"], "FAIL")
            floored = assess(cell, drift, bounds)
            self.assertEqual(floored["verdict"], "PASS")
            self.assertEqual(floored["threshold_source"], "null-floor")
            # A candidate spread of 2.3% fails the flat 2% bound and passes the null's 2.5%.
            noisy = [self.round([100, 98.85, 101.15, 100], n=4)]
            self.assertIn("stability boundary", " ".join(assess(cell, noisy)["reasons"]))
            self.assertNotIn("stability boundary", " ".join(assess(cell, noisy, bounds)["reasons"]))
            # The floor is a floor, not a pass: a 1.5% loss still fails with it.
            real = [self.round([100.1, 98.5, 98.5, 99.9], n=4)]
            self.assertEqual(assess(cell, real, bounds)["verdict"], "FAIL")
            # NULL_MODE never vetoes on spread or threshold; measurement validity still applies.
            self.assertEqual(assess(cell, real, NULL_MODE)["verdict"], "PASS")
            self.assertIsNone(resolution_bounds(None, cell.id))
            self.assertIsNone(resolution_bounds(control, "other"))
            # Read-local above depth 1 floors at its measured scatter (4.6-6.5% on identical bytes).
            rl = replace(self.cell, score="rate", read_local=1, instances=4)
            drift4 = [self.round([100.5, 96.5, 96.5, 99.5], n=4)]          # ~4% loss
            a = assess(rl, drift4)
            self.assertEqual((a["verdict"], a["threshold_source"]), ("PASS", "read-local-floor"))
            self.assertEqual(a["threshold_pct"], READ_LOCAL_THRESHOLD_FLOOR_PCT)
            # It is a floor, not a licence: a 7% loss on the same cell still fails.
            self.assertEqual(assess(rl, [self.round([100.5, 93., 93., 99.5], n=4)])["verdict"], "FAIL")
            # Depth 1 and non-read-local cells keep the tighter thresholds.
            off = replace(self.cell, score="rate", read_local=0, instances=4)
            self.assertEqual(assess(off, drift4)["verdict"], "FAIL")
            p1 = replace(self.cell, score="latency", read_local=1, depth=1, instances=0)
            self.assertNotEqual(assess(p1, [self.round([100] * 4, n=1)]).get("threshold_source"),
                                "read-local-floor")
            # The blocker command's p99.9 has its own threshold and must follow the same contract.
            tail = replace(self.cell, score="p999", op="REORDER", instances=4)
            def tail_round(short, long_):
                r = self.round([100] * 4, n=4)
                for run, s_, l_ in zip(r["runs"], short, long_):
                    run.update(p999_ms=s_, long_p999_ms=l_)
                return r
            # long p99.9 drifts +0.8% (B slower) against a reference that repeats to 0.3%.
            drift_tail = [tail_round([1., 1., 1., 1.], [1.0015, 1.0095, 1.0095, .9985])]
            self.assertIn("long-command p99.9", " ".join(assess(tail, drift_tail)["reasons"]))
            tail_control = {"null_control": {"resolution": [
                dict(cell=tail.id, instances=4, metric="p999_ms", delta_pct=0., absolute_delta_pct=0.,
                     reference_spread_pct=.1, candidate_spread_pct=.1, within_reference_spread=True),
                dict(cell=tail.id, instances=4, metric="long_p999_ms", delta_pct=1., absolute_delta_pct=1.,
                     reference_spread_pct=.3, candidate_spread_pct=.3, within_reference_spread=False)]}}
            tb = resolution_bounds(tail_control, tail.id)
            self.assertNotIn("long-command p99.9", " ".join(assess(tail, drift_tail, tb)["reasons"]))
            self.assertNotIn("long-command p99.9", " ".join(assess(tail, drift_tail, NULL_MODE)["reasons"]))

        def test_null_resolution_retains_a_failing_escalation_probe(self):
            from abba_evidence import null_resolution
            cell = replace(self.cell, score="rate")
            good = self.round([100] * 4, n=1)
            bad = self.round([100, 101, 101, 100], n=2)
            report = {"cells": [dict(cell=cell_receipt(cell), rounds=[good, bad],
                                     assessment={"instances": 1, "verdict": "PASS"})]}
            checks = null_resolution(report)
            probe = [row for row in checks if row["instances"] == 2 and row["metric"] == "rate"]
            self.assertEqual(len(probe), 1)
            self.assertFalse(probe[0]["within_reference_spread"])
            self.assertAlmostEqual(probe[0]["absolute_delta_pct"], 1.)

        def test_aabb_is_rejected(self):
            runs = self.round([100] * 4)["runs"]
            runs[1]["arm"], runs[3]["arm"] = "A", "B"
            with self.assertRaises(ValueError):
                paired(runs)

        def test_regression_cannot_hide_in_reference_noise(self):
            rounds = [self.round([100, 98, 98, 100.1], n) for n in (1, 2)]
            a = assess(self.cell, rounds)
            self.assertEqual(a["verdict"], "FAIL")
            self.assertGreater(a["loss_pct"], a["threshold_pct"])
            self.assertTrue(saturation_done(self.cell, rounds))

        def test_flat_rate_just_under_98_busy_is_saturated(self):
            # The 2026-09-10 h12 shape: more load stops raising the rate while the server sits a
            # little under 98% busy, because the candidate is FASTER and needs less CPU for the
            # same offered work. That is a plateau, not an unsaturated cell, and it must not fail.
            rounds = [self.round([100] * 4, n, busy=97.1) for n in (1, 2, 4, 8)]
            self.assertEqual(assess(self.cell, rounds)["verdict"], "PASS")

        def test_flat_rate_below_the_busy_floor_still_fails(self):
            # A plateau does not excuse an idle server: below the floor the cell is rejected even
            # though more load changes nothing, because that much headroom can absorb a regression.
            rounds = [self.round([100] * 4, n, busy=BUSY_FLOOR - 1) for n in (1, 2, 4, 8)]
            self.assertEqual(assess(self.cell, rounds)["verdict"], "FAIL")
            self.assertFalse(saturation_done(self.cell, rounds))

        def test_verdict_is_taken_at_the_peak_not_the_last_block(self):
            # Congestion collapse: h12 peaked at 2 instances and decayed by 16. Judging the last
            # block scores a deliberately degraded measurement. The peak is the measurement; the
            # block above it exists only to prove it is a peak.
            rounds = [self.round([100, 100, 100, 100], 1),
                      self.round([200, 240, 240, 200], 2),   # peak, candidate clearly ahead
                      self.round([150, 150, 150, 150], 4)]   # congestion past the peak
            a = assess(self.cell, rounds)
            self.assertEqual(a["instances"], 2)
            self.assertGreater(a["delta_pct"], 15)
            self.assertEqual(a["verdict"], "PASS")

        def test_missing_required_knob_refuses_both_arms_even_when_off(self):
            support = {arm: {name: True for name in ("thread-mode", "read-local", "reorder")}
                       for arm in ("A", "B")}
            cell = Cell("strict", "2s", 0, 0, 0, "SET", 32, 512)
            for arm in ("A", "B"):
                for name in ("read-local", "reorder"):
                    for value in (0, 1):
                        broken = {key: dict(row) for key, row in support.items()}
                        broken[arm][name] = False
                        wanted = replace(cell, **{name.replace("-", "_"): value})
                        with self.subTest(arm=arm, name=name, value=value), self.assertRaisesRegex(
                                KnobNotAccepted, f"KNOB_NOT_ACCEPTED: arm={arm} --{name} {value}"):
                            knob_plan(wanted, broken)

        def test_retired_overlap_refuses_enabled_recipes_and_boots(self):
            support = {arm: {name: True for name in ("thread-mode", "read-local", "reorder")}
                       for arm in ("A", "B")}
            cell = Cell("strict", "2s", 0, 0, 0, "SET", 32, 512)
            with self.assertRaisesRegex(KnobNotAccepted, "RETIRED_KNOB: overlap=1"):
                knob_plan(replace(cell, overlap=1), support)
            plans, notes = knob_plan(cell, support)
            self.assertEqual(plans["A"], plans["B"])
            self.assertNotIn("overlap", plans["A"])
            self.assertTrue(any("neither arm" in note for note in notes))
            for arm in ("A", "B"):
                require_retired_overlap_off({}, arm)
                require_retired_overlap_off({"overlap": "0", "overlap_enabled": "0"}, arm)
                for field in ("overlap", "overlap_enabled", "x_overlap"):
                    for value in ("1", "2", "bad"):
                        with self.assertRaisesRegex(KnobNotAccepted, "RETIRED_OVERLAP_ENABLED"):
                            require_retired_overlap_off({field: value}, arm)

        def test_a_pinned_cell_needs_no_second_rung(self):
            pinned = Cell("hp", "2s", 0, 1, 0, "SET", 32, 512, instances=2)
            rounds = [self.round([100, 100, 100, 100], 2, mode="2s")]
            self.assertEqual(assess(pinned, rounds)["verdict"], "PASS")

        def test_a_pin_that_stops_saturating_fails_and_says_how_to_fix_it(self):
            # A candidate fast enough to outgrow its pinned load must not be measured in headroom.
            pinned = Cell("hp", "2s", 0, 1, 0, "SET", 32, 512, instances=2)
            rounds = [self.round([100] * 4, 2, busy=BUSY_FLOOR - 5, mode="2s")]
            a = assess(pinned, rounds)
            self.assertEqual(a["verdict"], "FAIL")
            self.assertTrue(any("re-pin" in r for r in a["reasons"]), a["reasons"])

        def test_a_peak_at_the_top_is_not_yet_proven(self):
            # Still climbing: without a higher probe that fails to beat it, the top block might
            # simply be the last one we ran.
            rounds = [self.round([100] * 4, 1), self.round([200] * 4, 2)]
            self.assertIn("n=2: no higher-instance confirmation block", assess(self.cell, rounds)["reasons"])
            self.assertFalse(saturation_done(self.cell, rounds))

        def test_fastest_arm_still_gaining_fails(self):
            rounds = [self.round([100, 110, 110, 100], 1), self.round([100, 120, 120, 100], 2)]
            self.assertFalse(saturation_done(self.cell, rounds))
            self.assertEqual(assess(self.cell, rounds)["verdict"], "FAIL")

        def test_one_probe_cannot_prove_plateau(self):
            self.assertEqual(assess(self.cell, [self.round([100] * 4)])["verdict"], "FAIL")

        def test_busy_floor_applies_to_every_run_of_the_judged_block(self):
            # One idle run inside the block being judged is enough to reject it.
            for index in range(4):
                for pinned in (False, True):
                    with self.subTest(index=index, pinned=pinned):
                        cell = replace(self.cell, instances=1 if pinned else 0)
                        rounds = [self.round([100] * 4, n) for n in ((1,) if pinned else (1, 2))]
                        rounds[0]["runs"][index]["saturation"] = saturation_record(score=50)
                        self.assertEqual(assess(cell, rounds)["verdict"], "FAIL")

        def test_split_local_io_can_saturate_with_idle_executors(self):
            cell = replace(self.cell, mode="2s", instances=1)
            block = self.round([100] * 4, mode="2s")
            for run in block["runs"]:
                run["busy_pct"] = 49.5
                run["saturation"] = saturation_record("2s", inactive_roles=("ex",))
            result = assess(cell, [block])
            self.assertEqual(result["verdict"], "PASS", result["reasons"])
            self.assertEqual(result["busy_pct_abba"], [49.5] * 4)
            self.assertTrue(all(value >= BUSY_FLOOR for value in result["saturation_pct_abba"]))
            # The corrected role witness does not remove the higher-capacity probe.
            self.assertEqual(assess(replace(cell, instances=0), [block])["verdict"], "FAIL")

        def test_legacy_busy_cannot_replace_missing_or_forged_saturation_evidence(self):
            for absent in (True, False):
                block = self.round([100] * 4)
                if absent:
                    block["runs"][1].pop("saturation")
                else:
                    block["runs"][1]["saturation"]["threads"][0]["ops_delta"] = 0
                result = assess(replace(self.cell, instances=1), [block])
                self.assertEqual(result["verdict"], "FAIL")
                self.assertFalse(result["measurement_valid"])

        def test_saturation_from_another_window_is_rejected(self):
            block = self.round([100] * 4)
            block["runs"][0]["window_seconds"] = 21
            result = assess(replace(self.cell, instances=1), [block])
            self.assertFalse(result["measurement_valid"])
            self.assertTrue(any("do not span" in reason for reason in result["reasons"]))

        def test_pinned_floor_cannot_borrow_occupancy_outside_central_window(self):
            block = self.round([100] * 4)
            for run in block["runs"]:
                run.update(saturation=saturation_record(score=98, window_seconds=1000),
                           midpoint_monotonic=501)
            result = assess(replace(self.cell, instances=1), [block])
            self.assertEqual(result["verdict"], "FAIL")
            self.assertEqual(result["saturation_pct_abba"], [0] * 4)

        def test_reference_noise_cannot_turn_a_bad_session_green(self):
            rounds = [self.round([100, 99, 99, 103], n) for n in (1, 2)]
            self.assertEqual(assess(self.cell, rounds)["verdict"], "FAIL")

        def test_stable_equal_arms_pass(self):
            rounds = [self.round([100, 100, 100, 100], n) for n in (1, 2)]
            self.assertEqual(assess(self.cell, rounds)["verdict"], "PASS")
            self.assertEqual(assess(self.cell, rounds)["threshold_pct"], 0)

        def test_depth_one_uses_latency_and_is_exempt(self):
            c = Cell("p1", "2s", 0, 0, 0, "GET", 1, 512)
            a = assess(c, [self.round([100] * 4, busy=10, latency=[1, 1.1, 1.1, 1.001], mode="2s")])
            self.assertEqual(a["verdict"], "FAIL")
            self.assertTrue(a["saturation_exempt"])
            self.assertGreater(a["loss_pct"], 9)
            self.assertEqual(assess(c, [self.round([100] * 4, busy=10, mode="2s")])["verdict"], "PASS")
            # This escalation repair must not add a throughput score to the p1 latency gate.
            self.assertEqual(assess(c, [self.round([100, 100, 100, 120], busy=10, mode="2s")])["verdict"], "PASS")

        def test_worst_failure_not_an_average(self):
            rows = [{"cell": {"id": "slow"}, "verdict": "FAIL", "assessment": {"margin_pct": 3}}]
            rows += [{"cell": {"id": str(i)}, "verdict": "PASS", "assessment": {"margin_pct": -90}}
                     for i in range(31)]
            self.assertEqual(overall(rows), ("FAIL", "slow"))

        def test_historical_numbers_are_not_inputs(self):
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                f = Path(tmp) / "cells"
                f.write_text("h01 | 1s | rl=0 | ov=0 | ro=0 | GET | p32 | 512 | garbage | stale | ignored\n")
                self.assertEqual(read_cells(f), [self.cell])
                f.write_text(f.read_text() * 2)
                with self.assertRaises(ValueError):
                    read_cells(f)

        def test_reference_must_match_last_push(self):
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                directory = Path(tmp)
                binary = directory / "tomokv-old-1234567"
                binary.write_text("old")
                binary.chmod(0o700)
                (directory / "MANIFEST.md").write_text("| `tomokv-old-1234567` | 1234567 | old |\n")
                self.assertIsNone(manifest_reference(directory, "abcdef0" + "0" * 33))
                self.assertEqual(manifest_reference(directory, "1234567" + "0" * 33), binary)

        def test_legacy_reorder_maps_explicitly_without_dropping_knobs(self):
            support = {arm: {k: True for k in ("thread-mode", "read-local", "reorder")}
                       for arm in ("A", "B")}
            support["A"].update(reorder=False, **{"x-ex-sched": True})
            plans, notes = knob_plan(replace(self.cell, overlap=0), support)
            self.assertIn("x-ex-sched", plans["A"])
            self.assertIn("reorder", plans["B"])
            self.assertTrue(any("as --x-ex-sched" in note for note in notes))

        def test_idle_spinning_is_not_busy(self):
            start = {0: {"role": "fused", "busy": 0, "idle": 0}}
            end = {0: {"role": "fused", "busy": 1, "idle": 99}}
            self.assertEqual(busy_between(start, end)[0], 1)
            with self.assertRaises(RuntimeError):
                busy_between(start, start)

        def test_raw_role_deltas_preserve_idle_executor_evidence(self):
            start = {0: {"role": "io", "busy": 10, "idle": 20},
                     1: {"role": "ex", "busy": 30, "idle": 40}}
            end = {0: {"role": "io", "busy": 108, "idle": 22},
                   1: {"role": "ex", "busy": 30, "idle": 140}}
            self.assertEqual(busy_deltas(start, end), {
                0: {"role": "io", "busy_ns": 98, "idle_ns": 2},
                1: {"role": "ex", "busy_ns": 0, "idle_ns": 100}})
            self.assertEqual(busy_between(start, end), (49, {0: 98, 1: 0}))

        def test_load_escalation_preserves_total_connections(self):
            load = list(range(64, 128)) + list(range(192, 256))
            for n in sorted(set(LADDER) | {3}):
                layout = load_layout(load, n, 512)
                self.assertEqual(sum(x["threads"] * x["clients"] for x in layout), 512)
                assigned = [c for x in layout for c in x["cpus"]]
                self.assertEqual(sorted(assigned), load)
                self.assertEqual(len(assigned), len(set(assigned)))

        def fake_main(self, *, pin="-", depth=32, escalate=False, busy=99.9,
                      climbing=False, ceiling=16, contend_after=None, reference_error=None, rates=None,
                      run_overrides=None, load_cores="32-127", load_smt="160-255",
                      diagnostic_profile=0, candidate_missing=False,
                      diagnostic_pin_load_workers=0, diagnostic_load_startup_seconds=0):
            # Invoke main() and its real load layout, not assess() with fabricated
            # rounds. The regression was in the loop that PRODUCES rounds, and a
            # pin=3/512 fixture also catches silently skipping a non-doubling pin.
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                directory = Path(tmp)
                binary = directory / "candidate"
                binary.write_bytes(b"test identity; never executed")
                binary.chmod(0o700)
                source = directory / "cells"
                source.write_text(f"hp | 1s | rl=1 | ov=0 | ro=0 | GET | p{depth} | 512 | stale | stale | {pin}\n")
                output = directory / "out"
                argv = ["abbagate.py", "--candidate", str(binary), "--cells", str(source),
                        "--output", str(output), "--memtier", sys.executable,
                        "--server-cores", "0-31", "--server-smt", "", "--load-cores", load_cores,
                        "--load-smt", load_smt, "--max-instances", str(ceiling)] + (["--escalate"] if escalate else [])
                with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, {}, clear=True):
                    args = parse_args()
                if candidate_missing:
                    args.candidate = directory / "missing-candidate"
                    self.assertFalse(args.candidate.exists())
                order, layouts = [], []
                self.support_calls = []

                def support_probe(*args):
                    self.support_calls.append(args)
                    return True

                def measure(runner, cell, arm, sequence, instances, knobs):
                    order.append((instances, arm))
                    layouts.append(load_layout(runner.load_cpus, instances, cell.conns))
                    if contend_after == len(order):
                        self.quiet.check.side_effect = QuietViolation("PID 123 (foreign): one CPU tick")
                        witness = {"interference": {"processes": [{"pid": 123, "cpu_ticks": 1}]},
                                   "samples": 4, "complete": False}
                        self.quiet.evidence.return_value = witness
                        self.quiet.close.return_value = witness
                    value = rates[instances][sequence - 1] if rates else instances * 100 if climbing else 100
                    result = dict(arm=arm, rate=value, complete=True, instances=instances,
                                  load_layout=layouts[-1], busy_pct=busy, latency_ms=1,
                                  window_seconds=20, midpoint_monotonic=11,
                                  saturation=saturation_record(cell.mode, busy))
                    if run_overrides:
                        result.update(run_overrides(instances, sequence))
                    return result

                provenance = dict(source="test", commit="0" * 40, sha256=sha256(binary))
                stream = io.StringIO()
                with mock.patch.object(Runner, "measure", measure), \
                     mock.patch(__name__ + ".resolve_reference", return_value=(binary, provenance),
                                side_effect=reference_error), \
                     mock.patch(__name__ + ".accepted", side_effect=support_probe), \
                     mock.patch(__name__ + ".check_placement"), \
                     mock.patch.object(os, "sched_setaffinity"), \
                     mock.patch.dict(os.environ, {"GATE_QUIET_FILE": ""}), \
                     contextlib.redirect_stdout(stream):
                    rc = main(args, diagnostic_profile=diagnostic_profile,
                              diagnostic_pin_load_workers=diagnostic_pin_load_workers,
                              diagnostic_load_startup_seconds=diagnostic_load_startup_seconds)
                return rc, order, layouts, json.loads((output / "results.json").read_text()), stream.getvalue()

        def test_missing_candidate_executable_is_rejected(self):
            rc, calls, layouts, report, _ = self.fake_main(candidate_missing=True)
            self.assertEqual((rc, calls, layouts), (1, [], []))
            self.assertEqual(report["verdict"], "FAIL")
            self.assertIn("RuntimeError: candidate executable unavailable:", report["reason"])
            self.assertTrue(report["reason"].endswith("/missing-candidate"), report["reason"])
            self.assertEqual(self.support_calls, [])

        def test_profile_cannot_be_enabled_in_normal_gate_or_cli(self):
            rc, calls, _, report, _ = self.fake_main(pin=4, diagnostic_profile=1)
            self.assertEqual((rc, calls), (1, []))
            self.assertIn("permanently untrusted diagnostic", report["reason"])
            self.assertFalse(report["measurement_valid"])
            with mock.patch.object(sys, "argv", ["abbagate.py", "--profile", "1"]), \
                 contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                parse_args()

        def test_worker_pinning_and_startup_allowance_cannot_enter_normal_gate(self):
            for pin, allowance in ((1, 5), (0, 5), (1, 0)):
                rc, calls, _, report, _ = self.fake_main(pin=4,
                    diagnostic_pin_load_workers=pin, diagnostic_load_startup_seconds=allowance)
                self.assertEqual((rc, calls), (1, []))
                self.assertFalse(report["measurement_valid"])
                self.assertFalse(report["normal_gate_eligible"])
            for option, value in (("--pin-load-workers", "1"), ("--load-startup-seconds", "5")):
                with mock.patch.object(sys, "argv", ["abbagate.py", option, value]), \
                     contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                    parse_args()

        def test_contender_invalidates_real_loop_without_retry_or_threshold_change(self):
            threshold_before = paired(self.round([100, 100, 100, 100])["runs"])["threshold_pct"]
            rc, order, _, report, _ = self.fake_main(pin=4, contend_after=2)
            self.assertEqual(rc, 1)
            self.assertEqual(order, [(4, "A"), (4, "B")])
            self.assertFalse(report["measurement_valid"])
            self.assertEqual(report["quiet_box"]["interference"]["processes"][0]["pid"], 123)
            self.assertEqual(len(report["cells"][0]["rounds"][0]["runs"]), 2)
            self.assertFalse(report["cells"][0]["instrument_valid"])
            self.assertIn("QuietViolation", report["reason"])
            self.assertEqual(paired(self.round([100, 100, 100, 100])["runs"])["threshold_pct"], threshold_before)

        def test_changed_harness_invalidates_the_real_measurement_loop(self):
            with mock.patch(__name__ + ".harness_fingerprint", side_effect=[
                    {"sha256": "a" * 64}, {"sha256": "b" * 64}]):
                rc, measurements, _, report, _ = self.fake_main(pin="4")
            self.assertEqual(rc, 1)
            self.assertEqual(len(measurements), 4)
            self.assertFalse(report["measurement_valid"])
            self.assertFalse(report["cells"][0]["instrument_valid"])
            self.assertIn("harness changed", report["reason"])

        def test_changed_instrument_invalidates_the_real_measurement_loop(self):
            original = instrument_fingerprint(ROOT)
            with mock.patch(__name__ + ".instrument_fingerprint", side_effect=[
                    original, {**original, "sha256": "b" * 64}]):
                rc, measurements, _, report, _ = self.fake_main(pin="4")
            self.assertEqual((rc, len(measurements)), (1, 4))
            self.assertFalse(report["measurement_valid"])
            self.assertIn("instrument changed", report["reason"])

        def test_contended_preflight_never_reaches_support_or_measurement(self):
            self.quiet.start.side_effect = QuietViolation("foreign compiler is active")
            rc, order, _, report, _ = self.fake_main(pin=4)
            self.assertEqual(rc, 1)
            self.assertEqual(order, [])
            self.assertEqual(report["cells"], [])
            self.assertEqual(self.support_calls, [])
            self.assertIn("foreign compiler", report["reason"])
            self.assertFalse(report["measurement_valid"])

        def test_real_main_passes_actual_measurement_window_to_quiet_monitor(self):
            for window in (10, 20):
                with mock.patch(__name__ + ".WINDOW", window):
                    _, measurements, _, _, _ = self.fake_main(pin=4)
                self.assertEqual(len(measurements), 4)
                self.assertEqual(self.quiet_factory.call_args.kwargs["window_seconds"], window)

        def test_real_loop_passes_selected_port_and_preserves_cpu_samples(self):
            _, measurements, _, report, _ = self.fake_main(pin=4)
            self.assertEqual(len(measurements), 4)
            self.assertEqual(self.quiet_factory.call_args.kwargs["ports"], (8700,))
            self.assertEqual(self.quiet_factory.call_args.kwargs["sample_artifact"].name, "quiet-samples.jsonl")
            self.assertEqual(report["quiet_box"]["policy"], "selected-core-port-budget-v1")

        def test_final_observation_can_fail_completed_real_loop(self):
            def close():
                self.quiet.check.side_effect = QuietViolation("foreign activity at final sample")
                return {"interference": {"error": "final sample"}, "samples": 5, "complete": False}
            self.quiet.close.side_effect = close
            rc, order, _, report, _ = self.fake_main(pin=4)
            self.assertEqual(rc, 1)
            self.assertEqual(len(order), 4)
            self.assertEqual(report["verdict"], "FAIL")
            self.assertFalse(report["measurement_valid"])
            self.assertFalse(report["cells"][0]["instrument_valid"])

        def test_contamination_during_reference_skip_still_fails_whole_tier(self):
            def close():
                self.quiet.check.side_effect = QuietViolation("foreign work during reference lookup")
                return {"interference": {"error": "foreign work"}, "complete": False}
            self.quiet.close.side_effect = close
            rc, order, _, report, _ = self.fake_main(pin=4, reference_error=Skip("reference missing"))
            self.assertEqual(rc, 1)
            self.assertEqual(order, [])
            self.assertEqual(report["verdict"], "FAIL")
            self.assertFalse(report["measurement_valid"])

        def test_pin_drives_real_loop_to_exactly_four_measurements(self):
            for pin in (3, 4, 12):
                with self.subTest(pin=pin):
                    rc, order, layouts, result, output = self.fake_main(pin=pin)
                    self.assertEqual(rc, 3, output)  # No standing null: raw success cannot be trusted PASS.
                    self.assertEqual(result["statistical_verdict"], "PASS")
                    self.assertEqual(order, [(pin, arm) for arm in ORDER])
                    self.assertEqual(len(result["cells"][0]["rounds"]), 1)
                    self.assertIn("PINNED", output)
                    for layout in layouts:
                        self.assertEqual(sum(x["threads"] * x["clients"] for x in layout), 512)
                    if pin == 3:
                        self.assertEqual([x["threads"] for x in layouts[0]], [16, 16, 16])
                        self.assertEqual([x["clients"] for x in layouts[0]], [10, 11, 11])
                    if pin == 12:
                        self.assertEqual(sum(x["threads"] for x in layouts[0]), 192)
                        self.assertEqual(sorted(x["clients"] for x in layouts[0]), [2] * 4 + [3] * 8)

        def test_escalate_ignores_pin_and_drives_full_ladder(self):
            rc, order, _, result, output = self.fake_main(pin=3, escalate=True, climbing=True)
            self.assertEqual(order, [(n, arm) for n in sorted(set(LADDER) | {3}) for arm in ORDER])
            self.assertEqual(len(order), 28)
            self.assertEqual(rc, 1, output)  # Still rising at the ceiling is unproven saturation.
            self.assertIn("ESCALATE ignores pin=3", output)
            self.assertIn("n=16: no higher-instance confirmation block",
                          result["cells"][0]["assessment"]["reasons"])

        def test_real_escalation_accepts_positive_gain_inside_each_arms_repeatability(self):
            rates = {1: [99.9, 99.9, 100.1, 100.1], 2: [100, 100, 100.2, 100.2]}
            rc, order, layouts, result, output = self.fake_main(escalate=True, rates=rates)
            self.assertEqual(rc, 3, output)
            self.assertEqual(order, [(n, arm) for n in (1, 2) for arm in ORDER])
            selection = result["cells"][0]["assessment"]["load_selection"]
            self.assertEqual(selection["lowest_tested_qualifying_instances"], 1)
            self.assertEqual(selection["numerical_peak_instances"], 2)
            self.assertEqual(selection["confirmation_instances"], 2)
            self.assertEqual(selection["generator_headroom"], "UNPROVEN")
            self.assertEqual(selection["tested_rungs"][0]["load_layout"], layouts[0])
            for arm in ("reference", "candidate"):
                self.assertGreater(selection["tested_rungs"][0]["arm_gains_pct"][arm], 0)
                self.assertLess(selection["tested_rungs"][0]["arm_gains_pct"][arm],
                                selection["tested_rungs"][0]["arm_repeatability_pct"][arm])

        def test_real_escalation_cannot_discard_an_unstable_higher_probe(self):
            rates = {1: [100] * 4, 2: [99, 99, 102, 102], 4: [100] * 4}
            rc, order, _, result, output = self.fake_main(escalate=True, rates=rates)
            self.assertEqual(rc, 1, output)
            self.assertEqual(order, [(n, arm) for n in (1, 2) for arm in ORDER])
            row = result["cells"][0]
            self.assertEqual(row["assessment"]["load_selection"]["status"], "INVALID")
            self.assertFalse(row["assessment"]["measurement_valid"])
            self.assertTrue(any("measurement n=2" in reason and "stability boundary" in reason
                                for reason in row["assessment"]["reasons"]))
            self.assertIsNone(row["assessment"]["load_selection"]["lowest_tested_qualifying_instances"])
            self.assertEqual(len(row["rounds"][1]["runs"]), 4)

        def test_real_escalation_retests_existing_non_ladder_pin(self):
            rates = {1: [100] * 4, 2: [200] * 4, 3: [300] * 4, 4: [300] * 4}
            rc, order, layouts, result, output = self.fake_main(pin=3, escalate=True, rates=rates)
            self.assertEqual(rc, 3, output)
            self.assertEqual(order, [(n, arm) for n in (1, 2, 3, 4) for arm in ORDER])
            selection = result["cells"][0]["assessment"]["load_selection"]
            self.assertEqual(selection["lowest_tested_qualifying_instances"], 3)
            self.assertEqual(selection["confirmation_instances"], 4)
            self.assertEqual([r["instances"] for r in selection["lower_rung_rejections"]], [1, 2])
            self.assertTrue(all(r["reasons"] for r in selection["lower_rung_rejections"]))
            self.assertTrue(all(sum(p["threads"] * p["clients"] for p in layout) == 512 for layout in layouts))

        def test_real_escalation_does_not_hide_either_arms_different_knee(self):
            for slower in ("A", "B"):
                with self.subTest(slower=slower):
                    means = {1: (100, 90), 2: (200, 100), 4: (198, 150), 8: (197, 149)}
                    rates = {n: [pair[1 if arm == slower else 0] for arm in ORDER]
                             for n, pair in means.items()}
                    rc, order, _, result, output = self.fake_main(escalate=True, rates=rates)
                    self.assertEqual(order, [(n, arm) for n in (1, 2, 4, 8) for arm in ORDER])
                    self.assertEqual(rc, 1 if slower == "B" else 3, output)
                    selection = result["cells"][0]["assessment"]["load_selection"]
                    self.assertEqual(selection["numerical_peak_instances"], 2)
                    self.assertEqual(selection["lowest_tested_qualifying_instances"], 4)
                    self.assertEqual(selection["confirmation_instances"], 8)
                    reason = ("reference" if slower == "A" else "candidate") + " still gains"
                    self.assertTrue(any(reason in text for text in selection["lower_rung_rejections"][1]["reasons"]))
                    chosen = selection["tested_rungs"][selection["selected_index"]]
                    self.assertEqual(chosen["confirmation_shape"], "congestion")
                    self.assertEqual(selection["generator_headroom"], "UNPROVEN")

        def test_real_escalation_twelve_confirms_eight_with_more_workers(self):
            rates = {n: [min(n, 8) * 100] * 4 for n in LADDER}
            rc, order, layouts, result, output = self.fake_main(escalate=True, rates=rates)
            self.assertEqual(rc, 3, output)
            self.assertEqual(order, [(n, arm) for n in (1, 2, 4, 8, 12) for arm in ORDER])
            self.assertEqual(len(order), 20)
            workers = {n: sum(p["threads"] for p in layout)
                       for (n, _), layout in zip(order, layouts)}
            self.assertEqual(workers, {1: 16, 2: 32, 4: 64, 8: 128, 12: 192})
            for layout in layouts:
                assigned = [cpu for p in layout for cpu in p["cpus"]]
                self.assertEqual(sorted(assigned), list(range(32, 128)) + list(range(160, 256)))
                self.assertEqual(sum(p["threads"] * p["clients"] for p in layout), 512)
            selection = result["cells"][0]["assessment"]["load_selection"]
            self.assertEqual(selection["lowest_tested_qualifying_instances"], 8)
            self.assertEqual(selection["confirmation_instances"], 12)
            self.assertEqual(selection["generator_headroom"], "UNPROVEN")

        def test_real_escalation_sixteen_cannot_credit_fewer_workers_than_twelve(self):
            rates = {n: [min(n, 12) * 100] * 4 for n in LADDER}
            rc, order, layouts, result, output = self.fake_main(escalate=True, rates=rates)
            self.assertEqual(rc, 1, output)
            self.assertEqual(order, [(n, arm) for n in LADDER for arm in ORDER])
            self.assertEqual(len(order), 24)
            workers = {n: sum(p["threads"] for p in layout)
                       for (n, _), layout in zip(order, layouts)}
            self.assertEqual(workers, {1: 16, 2: 32, 4: 64, 8: 128, 12: 192, 16: 128})
            selection = result["cells"][0]["assessment"]["load_selection"]
            self.assertIsNone(selection["lowest_tested_qualifying_instances"])
            self.assertIn("higher instance count did not increase generator worker capacity",
                          selection["tested_rungs"][-2]["rejection_reasons"])

        def test_real_escalation_cannot_call_same_worker_count_more_capacity(self):
            # A smaller explicitly assigned load pool makes n=4 and n=8 both use
            # 64 workers. Even a clean plateau cannot turn more processes into
            # evidence of greater worker capacity; retain every rejected probe.
            rates = {n: [(400 if n == 8 else min(n, 12) * 100)] * 4 for n in LADDER}
            rc, order, layouts, result, output = self.fake_main(
                escalate=True, rates=rates, load_cores="32-79", load_smt="160-207")
            self.assertEqual(rc, 1, output)
            self.assertEqual(order, [(n, arm) for n in LADDER for arm in ORDER])
            self.assertEqual(len(order), 24)
            workers = {n: sum(p["threads"] for p in layout)
                       for (n, _), layout in zip(order, layouts)}
            self.assertEqual(workers[4], 64)
            self.assertEqual(workers[8], workers[4])
            selection = result["cells"][0]["assessment"]["load_selection"]
            self.assertIsNone(selection["lowest_tested_qualifying_instances"])
            rung = next(row for row in selection["tested_rungs"] if row["instances"] == 4)
            self.assertIn("higher instance count did not increase generator worker capacity",
                          rung["rejection_reasons"])

        def test_real_escalation_accepts_twelve_as_cli_ceiling(self):
            rc, order, _, result, output = self.fake_main(escalate=True, climbing=True, ceiling=12)
            self.assertEqual(rc, 1, output)
            self.assertEqual(order, [(n, arm) for n in (1, 2, 4, 8, 12) for arm in ORDER])
            self.assertEqual(len(order), 20)
            self.assertIn("n=12: no higher-instance confirmation block",
                          result["cells"][0]["assessment"]["reasons"])

        def test_real_escalation_incomplete_measurement_is_permanent_failure(self):
            rc, order, _, result, output = self.fake_main(escalate=True,
                run_overrides=lambda n, sequence: {"complete": False} if n == 1 and sequence == 2 else {})
            self.assertEqual(rc, 1, output)
            self.assertEqual(order, [(1, arm) for arm in ORDER])
            self.assertFalse(result["cells"][0]["assessment"]["measurement_valid"])

        def test_escalate_cannot_borrow_pin_for_a_single_block(self):
            rc, order, _, result, _ = self.fake_main(pin=1, escalate=True, ceiling=1)
            self.assertEqual(order, [(1, arm) for arm in ORDER])
            self.assertEqual(rc, 1)
            self.assertIn("n=1: no higher-instance confirmation block",
                          result["cells"][0]["assessment"]["reasons"])

        def test_pin_that_outgrows_load_fails_after_four_and_names_remedy(self):
            rc, order, _, result, _ = self.fake_main(pin=3, busy=BUSY_FLOOR - 1)
            self.assertEqual(order, [(3, arm) for arm in ORDER])
            self.assertEqual(rc, 1)
            reasons = result["cells"][0]["assessment"]["reasons"]
            self.assertTrue(any("re-pin it with --escalate" in reason for reason in reasons), reasons)

        def test_unpinned_real_loop_searches_and_says_so(self):
            rc, order, _, _, output = self.fake_main()
            self.assertEqual(rc, 3, output)
            self.assertEqual(order, [(n, arm) for n in (1, 2) for arm in ORDER])
            self.assertIn("UNPINNED", output)

        def test_depth_one_ignores_deep_pipeline_pin(self):
            rc, order, _, result, output = self.fake_main(pin=3, depth=1, busy=1)
            self.assertEqual(rc, 3, output)
            self.assertEqual(order, [(1, arm) for arm in ORDER])
            self.assertTrue(result["cells"][0]["assessment"]["saturation_exempt"])

        def test_pin_beyond_budget_is_loud_not_an_unreached_measurement(self):
            rc, order, _, result, output = self.fake_main(pin=4, ceiling=2)
            self.assertEqual(rc, 1, output)
            self.assertEqual(order, [])
            self.assertIn("pinned load level 4 exceeds", result["cells"][0]["reason"])

        def test_explicit_axes_and_binary_arguments(self):
            argv = ["abbagate.py", "--candidate-binary", "/candidate", "--reference-binary", "/reference",
                    "--server-cores", "0-7", "--server-smt", "128-135", "--load-cores", "8-15",
                    "--load-smt", "136-143", "--ports", "19000-19009"]
            with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, {}, clear=True):
                args = parse_args()
            self.assertEqual(args.candidate, Path("/candidate"))
            self.assertEqual(args.reference_binary, Path("/reference"))
            runner = Runner(args, Path("/unused"), {}, Children())
            self.assertEqual(runner.server_cpus, list(range(8)) + list(range(128, 136)))
            self.assertEqual(runner.load_cpus, list(range(8, 16)) + list(range(136, 144)))
            self.assertEqual(select_port(args.ports, args.port), (19000, (19000, 19009)))
            with mock.patch.object(sys, "argv", ["abbagate.py"]), \
                 mock.patch.dict(os.environ, {}, clear=True):
                defaults = parse_args()
            self.assertEqual((defaults.server_smt, defaults.load_smt), ("", None))

        def test_standalone_defaults_use_all_other_physical_and_smt_load_cores(self):
            topology = {cpu: frozenset((cpu % 128, cpu % 128 + 128)) for cpu in range(256)}
            for explicit_smt in (None, ""):
                with self.subTest(load_smt=explicit_smt):
                    args = argparse.Namespace(server_cores=None, server_smt="", load_cores=None, load_smt=explicit_smt)
                    with mock.patch(__name__ + ".read_topology", return_value=topology), \
                         mock.patch(__name__ + ".permitted_cpus", return_value=set(range(256))):
                        resolve_geometry(args)
                    self.assertEqual(cpus(args.server_cores), list(range(32)))
                    self.assertEqual(cpus(args.load_cores), list(range(32, 128)))
                    self.assertEqual(cpus(args.load_smt), list(range(160, 256)) if explicit_smt is None else [])

        def test_port_boundaries_reject_any_bind_outside_the_budget(self):
            self.assertEqual(select_port("7899-7899", None), (7899, (7899, 7899)))
            self.assertEqual(select_port("1-65535", 65535)[0], 65535)
            for permitted, selected in (("9000-9001", 8999), ("9000-9001", 9002),
                                        ("0-10", None), ("10-9", None), ("9-65536", None),
                                        ("9", None), ("9,10", None)):
                with self.subTest(permitted=permitted, selected=selected), self.assertRaises(ValueError):
                    select_port(permitted, selected)

        def test_bind_guard_accepts_owned_time_wait_that_plain_bind_rejects(self):
            import errno
            # Make the accepted peer the active closer, putting OUR server port into
            # TIME_WAIT. Connect only to this listener, on a kernel-assigned ephemeral port.
            with socket.socket() as listener, socket.socket() as client:
                listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                listener.settimeout(2)
                listener.bind(("127.0.0.1", int(os.environ.get("GATE_TEST_PORT", "0"))))
                listener.listen(1)
                address = listener.getsockname()
                client.settimeout(2)
                client.connect(address)
                remote = client.getsockname()
                peer, _ = listener.accept()
                peer.close()
                self.assertEqual(client.recv(1), b"")
            expected = [f"0100007F:{address[1]:04X}", f"0100007F:{remote[1]:04X}"]
            deadline = time.monotonic() + 2
            while True:
                states = [row.split()[3] for row in Path("/proc/net/tcp").read_text().splitlines()[1:]
                          if row.split()[1:3] == expected]
                if states == ["06"]:  # Prove TIME_WAIT opened; never skip the window.
                    break
                self.assertLess(time.monotonic(), deadline, f"owned connection never entered TIME_WAIT: {states}")
                time.sleep(.01)
            with socket.socket() as old_probe, self.assertRaises(OSError) as caught:
                old_probe.bind(address)
            self.assertEqual(caught.exception.errno, errno.EADDRINUSE)
            require_unbound_port(address[1])

        def test_bind_guard_rejects_live_listener_even_with_reuseport(self):
            import errno
            with socket.socket() as listener:
                listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
                listener.bind(("127.0.0.1", int(os.environ.get("GATE_TEST_PORT", "0"))))
                listener.listen(1)
                with self.assertRaises(OSError) as caught:
                    require_unbound_port(listener.getsockname()[1])
                self.assertEqual(caught.exception.errno, errno.EADDRINUSE)

        def test_placement_caps_physical_cores_and_preserves_explicit_smt(self):
            with mock.patch(__name__ + ".validate_axes") as validate:
                check_placement(list(range(32)), list(range(32, 64)), list(range(128, 160)), [])
                validate.assert_called_once_with(list(range(32)), list(range(128, 160)),
                                                 list(range(32, 64)), [])
                with self.assertRaises(ValueError):
                    check_placement(list(range(33)), [40])

        def test_explicit_reference_records_digest_without_fabricating_a_commit(self):
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                directory = Path(tmp)
                binary = directory / "reference"
                binary.write_bytes(b"caller identified reference")
                binary.chmod(0o700)
                with mock.patch.object(sys, "argv", ["abbagate.py", "--reference-binary", str(binary)]):
                    args = parse_args()
                with mock.patch(__name__ + ".git", side_effect=RuntimeError("no remote")):
                    actual, provenance = resolve_reference(args, directory)
                self.assertEqual(actual, binary)
                self.assertEqual(provenance["sha256"], sha256(binary))
                self.assertEqual(provenance["commit"], "caller-supplied, unverified")

        def test_real_orchestration_order_and_negative_control(self):
            # Exercise the actual driver loop and JSON/exit verdict, replacing only the
            # expensive measurement boundary. Removing comparison or reordering AABB fails.
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                directory = Path(tmp)
                binary = directory / "candidate"
                binary.write_bytes(b"test executable identity; never executed")
                binary.chmod(0o700)
                source = directory / "cells"
                source.write_text("h01 | 1s | rl=0 | ov=0 | ro=0 | GET | p32 | 512 | stale | stale | stale\n")
                for candidate_rate, expected in ((100, 3), (98, 1)):
                    output = directory / str(candidate_rate)
                    argv = ["abbagate.py", "--candidate", str(binary), "--cells", str(source),
                            "--output", str(output), "--memtier", sys.executable, "--max-instances", "2",
                            "--server-cores", "0-31", "--server-smt", "",
                            "--load-cores", "32-127", "--load-smt", ""]
                    # A correctness worker has only its small load affinity. Defaulting this
                    # serverless fixture to that affinity prevented main() from reaching even
                    # one fake measurement; an expected setup error proves no regression check.
                    # Keep fixture geometry and parser defaults independent of the live gate.
                    with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, {}, clear=True):
                        args = parse_args()
                    order = []

                    def measure(_self, cell, arm, sequence, instances, knobs):
                        order.append((instances, arm))
                        return dict(arm=arm, rate=100 if arm == "A" else candidate_rate,
                                    complete=True, instances=instances,
                                    load_layout=load_layout(_self.load_cpus, instances, cell.conns),
                                    busy_pct=99.9, latency_ms=1, saturation=saturation_record(cell.mode),
                                    window_seconds=20, midpoint_monotonic=11)

                    provenance = dict(source="test", commit="0" * 40, sha256=sha256(binary))
                    with mock.patch.object(Runner, "measure", measure), \
                         mock.patch(__name__ + ".resolve_reference", return_value=(binary, provenance)), \
                         mock.patch(__name__ + ".accepted", return_value=True), \
                         mock.patch(__name__ + ".check_placement"), \
                         mock.patch.object(os, "sched_setaffinity"), \
                         mock.patch.dict(os.environ, {"GATE_QUIET_FILE": ""}), \
                         contextlib.redirect_stdout(io.StringIO()):
                        self.assertEqual(main(args), expected)
                    self.assertEqual(order, [(n, a) for n in (1, 2) for a in ORDER])
                    result = json.loads((output / "results.json").read_text())
                    self.assertEqual(result["worst_cell"], "h01")
                    self.assertEqual(result["verdict"], "PARTIAL" if expected == 3 else "FAIL")

        def test_real_null_collection_comparison_and_subset_controls(self):
            import copy
            from abba_evidence import validate_comparison
            # Both control and comparison are produced by main's real measurement loop. A fake
            # clock replaces only elapsed workload time; boot/generator calls remain fake. This
            # observes counts and verdict publication rather than constructing rounds for assess.
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
                directory = Path(temporary)
                binary = directory / "candidate"
                binary.write_bytes(b"frozen identity, never executed")
                binary.chmod(0o700)
                source = directory / "cells"
                source.write_text(
                    "n1 | 1s | rl=1 | ov=0 | ro=1 | GET | p32 | 512 | - | - | 4 | atomic=1 | score=rate | mix=- | smoke=1\n"
                    "n2 | 2s | rl=0 | ov=0 | ro=1 | SET | p32 | 512 | - | - | 4 | atomic=1 | score=rate | mix=- | smoke=0\n")
                epoch, ticks = int(time.time()) - 10000, [0.]
                original_gmtime = time.gmtime
                sequence = [0]

                def run(*, collect=False, subset="full", control=None, candidate_rate=100, only="", escalate=False,
                        holdout=False):
                    sequence[0] += 1
                    out = directory / f"run-{sequence[0]}"
                    null_path = directory / "standing.json"
                    if control is not None:
                        null_path.write_text(json.dumps(control))
                    else:
                        null_path.unlink(missing_ok=True)
                    argv = ["abbagate.py", "--candidate", str(binary), "--cells", str(source), "--output", str(out),
                        "--memtier", sys.executable, "--server-cores", "0-31", "--load-cores", "32-127", "--load-smt", "",
                        "--subset", subset, "--collect-null", str(int(collect)), "--null-result", str(null_path),
                        "--null-holdout", str(int(holdout))]
                    if only:
                        argv += ["--only", only]
                    if escalate:
                        argv += ["--escalate"]
                    with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, {}, clear=True):
                        args = parse_args()
                    calls = []
                    quiet_started = epoch + ticks[0]
                    cpus_ = list(range(128))
                    quiet = mock.Mock()
                    def evidence():
                        count = max(2, int(epoch + ticks[0] - quiet_started))
                        return quiet_record(cpus=cpus_, samples=count, started_at=quiet_started,
                            finished_at=epoch + ticks[0], sample_artifact=out / "quiet-samples.jsonl")
                    quiet.evidence.side_effect = evidence
                    quiet.close.side_effect = evidence
                    def measure(_runner, cell, arm, index, instances, knobs):
                        from _nullrefresh_test import raw_run
                        calls.append((cell.id, instances, arm))
                        ticks[0] += WINDOW + 8
                        result = raw_run(cell, arm, instances, index,
                                         dict(load_cpus=_runner.load_cpus, server_cpus=_runner.server_cpus))
                        result.update(rate=100 if arm == "A" else candidate_rate, busy_pct=99.9)
                        return result
                    provenance = dict(source="fake reference", commit="0" * 40, sha256=sha256(binary))
                    with mock.patch.object(Runner, "measure", measure), \
                         mock.patch(__name__ + ".resolve_reference", return_value=(binary, provenance)) as resolve, \
                         mock.patch(__name__ + ".accepted", return_value=True), \
                         mock.patch(__name__ + ".check_placement"), \
                         mock.patch(__name__ + ".QuietMonitor", return_value=quiet), \
                         mock.patch.object(os, "sched_setaffinity"), \
                         mock.patch.object(time, "time", side_effect=lambda: epoch + ticks[0]), \
                         mock.patch.object(time, "monotonic", side_effect=lambda: ticks[0]), \
                         mock.patch.object(time, "gmtime", side_effect=lambda seconds=None:
                             original_gmtime(epoch + ticks[0] if seconds is None else seconds)), \
                         mock.patch.dict(os.environ, {"GATE_QUIET_FILE": ""}), \
                         contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                        rc = main(args)
                    if collect:
                        resolve.assert_not_called()
                    return rc, calls, json.loads((out / "results.json").read_text()), out

                rc, calls, control, control_out = run(collect=True)
                self.assertIn("null_control", control, control)
                self.assertEqual((rc, len(calls), control["verdict"], control["null_control"]["verdict"]),
                                 (3, 8, "PARTIAL", "PASS"))
                self.assertFalse(control["comparison_trusted"])
                self.assertEqual((control_out / "binary-A").read_bytes(), (control_out / "binary-B").read_bytes())
                original_source = source.read_text()
                source.write_text(original_source.replace(" | 4 | ", " | - | "))
                rc, calls, calibrated, _ = run(collect=True, escalate=True)
                source.write_text(original_source)
                self.assertEqual((rc, len(calls), calibrated["null_control"]["verdict"]), (3, 16, "PASS"))
                self.assertEqual(calibrated["coverage"]["requested_pending_pins"], ["n1", "n2"])
                self.assertEqual(calibrated["coverage"]["pending_pins"], [])
                self.assertEqual([row["cell"]["instances"] for row in calibrated["cells"]], [0, 0])
                # A +-1% delta on identical arms is the INSTRUMENT'S error. The null records it as
                # this cell's resolution instead of failing; a later comparison inherits it as a
                # floor on its threshold. Either sign is the same measurement.
                for rate in (99, 101):
                    rc, calls, noisy_null, _ = run(collect=True, candidate_rate=rate)
                    self.assertEqual((rc, len(calls), noisy_null["verdict"]), (3, 8, "PARTIAL"))
                    self.assertEqual(noisy_null["null_control"]["verdict"], "PASS")
                    rows = [r for r in noisy_null["null_control"]["resolution"] if r["metric"] == "rate"]
                    self.assertTrue(rows and all(abs(r["absolute_delta_pct"] - 1.) < 1e-6 for r in rows))
                    self.assertTrue(all(r["within_reference_spread"] is False for r in rows))
                rc, calls, unresolved_control, _ = run(collect=True, candidate_rate=103)
                self.assertEqual((rc, len(calls), unresolved_control["verdict"]), (3, 16, "PARTIAL"))
                self.assertEqual(unresolved_control["resolution_summary"]["unresolved_cells"], ["n1", "n2"])
                rc, calls, held, held_out = run(control=unresolved_control, holdout=True)
                self.assertEqual((rc, len(calls), held["statistical_verdict"], held["verdict"]),
                                 (0, 16, "PASS", "PASS"), held)
                self.assertFalse(held["comparison_trusted"])
                self.assertEqual(held["standing_null"]["status"], "MATCHED")
                self.assertEqual(read_json(held_out / "holdout-resolution.json")["verdict"], "PASS")
                def outside_floor_assertion():
                    rc, calls, held, held_out = run(control=unresolved_control, holdout=True, candidate_rate=90)
                    self.assertEqual((rc, len(calls), held["statistical_verdict"]), (1, 16, "FAIL"))
                    self.assertTrue((held_out / "holdout-resolution.json").is_file(),
                                    "outside-floor holdout must reach its resolution artifact")
                    self.assertEqual(read_json(held_out / "holdout-resolution.json")["verdict"], "FAIL")
                outside_floor_assertion()
                from _nullrefresh_test import throwaway
                with throwaway(sys.modules[__name__], "main", "if holdout:\n            # Matching",
                               "if False:\n            # Matching") as removed:
                    # The driver must see run()'s fake boot/quiet/clock globals;
                    # a copied namespace would freeze their unpatched versions.
                    import types
                    driver = types.FunctionType(removed.__code__, globals(), argdefs=removed.__defaults__)
                    driver.__kwdefaults__ = removed.__kwdefaults__
                    with mock.patch.object(sys.modules[__name__], "main", driver):
                        with self.assertRaisesRegex(AssertionError, "outside-floor holdout must reach"):
                            outside_floor_assertion()
                rc, calls, unresolved, _ = run(control=unresolved_control)
                self.assertEqual((rc, len(calls), unresolved["statistical_verdict"], unresolved["verdict"]),
                                 (3, 8, "UNRESOLVED", "UNRESOLVED"))
                self.assertFalse(unresolved["comparison_trusted"])
                self.assertEqual(unresolved["resolution_summary"]["pass_evidence_cells"], [])
                with self.assertRaisesRegex(ValueError, "comparison reporting-only"):
                    validate_comparison(unresolved, unresolved_control, now=epoch + ticks[0])
                rc, calls, loss, _ = run(control=unresolved_control, candidate_rate=90)
                self.assertEqual((rc, len(calls), loss["verdict"]), (1, 8, "FAIL"))
                rc, calls, improvement, _ = run(control=control, candidate_rate=101)
                self.assertEqual((rc, len(calls), improvement["verdict"]), (0, 8, "PASS"))
                binary.write_bytes(b"a later candidate may reuse this instrument control")
                rc, calls, report, _ = run()
                self.assertEqual((rc, len(calls), report["statistical_verdict"], report["verdict"]),
                                 (3, 8, "PASS", "PARTIAL"))
                self.assertTrue(report["measurement_valid"])
                self.assertFalse(report["comparison_trusted"])
                # CG4.7: real standing nulls are promoted. Keep replay strict for
                # every raw block while allowing a selected comparison to bind.
                control["promotion"] = {"kind": "synthetic promoted full control"}
                for subset, count in (("full", 8), ("smoke", 4)):
                    rc, calls, report, out = run(control=control, subset=subset)
                    self.assertEqual((rc, len(calls), report["verdict"]), (0, count, "PASS"), report)
                    self.assertTrue(report["comparison_trusted"])
                    self.assertNotEqual(report["candidate"]["sha256"], control["candidate"]["sha256"])
                    self.assertEqual(read_json(out / "null-control.json"), control)
                    validate_comparison(report, control, now=epoch + ticks[0])
                changed_correctness = copy.deepcopy(control)
                changed_correctness["receipt_harness_sha256"] = "f" * 64
                rc, calls, report, _ = run(control=changed_correctness, subset="smoke")
                self.assertEqual((rc, len(calls), report["comparison_trusted"]), (0, 4, True))
                rc, calls, report, _ = run(control=control, only="n1")
                self.assertEqual((rc, len(calls), report["verdict"], report["comparison_trusted"]),
                                 (3, 4, "PARTIAL", False))
                self.assertEqual(report["standing_null"]["status"], "MATCHED")
                with self.assertRaisesRegex(ValueError, "partial"):
                    validate_comparison(report, control, now=epoch + ticks[0])
                rc, calls, report, _ = run(control=[])
                self.assertEqual((rc, len(calls), report["statistical_verdict"], report["verdict"]),
                                 (3, 8, "PASS", "PARTIAL"))
                defects = {
                    "failed unselected cell": lambda c: c["cells"][1].update(verdict="FAIL"),
                    "missing inventory": lambda c: c.pop("cell_source"),
                    "instrument": lambda c: c["instrument_fingerprint"].update(sha256="f" * 64),
                    "old hash only": lambda c: c.pop("instrument_fingerprint"),
                    "generator": lambda c: c["environment"].update(memtier_sha256="f" * 64),
                    "window": lambda c: c.update(window_seconds=10),
                    "different bytes": lambda c: c["candidate"].update(sha256="f" * 64),
                    "quiet": lambda c: c["quiet_box"].update(complete=False),
                    "missing cell": lambda c: c["cells"].pop(),
                    "population": lambda c: c["environment"]["population_by_arm"].update(B="snapshot"),
                    "changed pin": lambda c: c["cells"][0]["cell"].update(instances=8),
                    "favorable null error": lambda c: [run.update(rate=101) for run in c["cells"][0]["rounds"][0]["runs"]
                                                        if run["arm"] == "B"],
                }
                for name, defect in defects.items():
                    broken = copy.deepcopy(control)
                    defect(broken)
                    with self.subTest(defect=name):
                        rc, calls, report, _ = run(control=broken, subset="smoke")
                        self.assertEqual((rc, len(calls), report["statistical_verdict"], report["verdict"]),
                                         (3, 4, "PASS", "PARTIAL"))
                        self.assertFalse(report["comparison_trusted"])
                rc, calls, report, _ = run(control=control, candidate_rate=98)
                self.assertEqual((rc, len(calls), report["statistical_verdict"], report["verdict"]),
                                 (1, 8, "FAIL", "FAIL"))
                # The same 2% on IDENTICAL bytes is not a regression, it is the instrument's error:
                # the null records it as this cell's resolution (and a later comparison would inherit
                # a 2% floor -- honest, since the instrument demonstrably cannot see below that).
                rc, calls, report, _ = run(collect=True, candidate_rate=98)
                self.assertEqual((rc, len(calls), report["statistical_verdict"], report["null_control"]["verdict"]),
                                 (3, 8, "PASS", "PASS"))
                res = [r for r in report["null_control"]["resolution"] if r["metric"] == "rate"]
                self.assertTrue(res and all(abs(r["absolute_delta_pct"] - 2.) < 1e-6 and
                                            r["within_reference_spread"] is False for r in res))
                ticks[0] += 86401
                rc, calls, report, _ = run(control=control)
                self.assertEqual((rc, len(calls), report["verdict"]), (3, 8, "PARTIAL"))
                self.assertIn("24 hours", report["standing_null"]["reason"])
                # Execute the gate's actual ABBA classifier with the collection's exit 3. The row
                # REPORTS and does not gate (owner ruling 2026-09-13), so it must count neither a
                # pass nor a failure, for any exit code -- the tally is untouched either way.
                gate = (ROOT / "tests/gate.sh").read_text()
                block = gate[gate.index('case "$ABBA_RC" in'):gate.index("\nphase abba-end")]
                for rc in (0, 1, 3):
                    script = (f'PASS=0; FAIL=0; ABBA_RC={rc}\nok(){{ PASS=$((PASS+1)); }}; '
                              'bad(){ FAIL=$((FAIL+1)); }; say(){ :; };\n')
                    checked = subprocess.run(["bash"], input=script + block + '\n[ "$PASS:$FAIL" = 0:0 ]\n',
                        text=True, capture_output=True)
                    self.assertEqual(checked.returncode, 0, f"rc={rc}: " + checked.stdout + checked.stderr)

        def test_physical_load_ceiling_keeps_unproven_saturation_red(self):
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                directory = Path(tmp)
                binary = directory / "candidate"
                binary.write_bytes(b"test executable identity; never executed")
                binary.chmod(0o700)
                source = directory / "cells"
                source.write_text("h01 | 1s | rl=1 | ov=0 | ro=0 | GET | p32 | 512 | stale | stale | -\n")
                output = directory / "out"
                argv = ["abbagate.py", "--candidate-binary", str(binary), "--cells", str(source),
                        "--output", str(output), "--memtier", sys.executable,
                        "--server-cores", "0-7", "--load-cores", "8-15", "--load-smt", "136-143"]
                with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, {}, clear=True):
                    args = parse_args()
                order = []

                def measure(_self, cell, arm, sequence, instances, knobs):
                    order.append((instances, arm))
                    if instances > 8:
                        raise RuntimeError("SMT cannot manufacture a ninth physical load group")
                    return dict(arm=arm, rate=instances * 100, busy_pct=99.9, latency_ms=1,
                                saturation=saturation_record(cell.mode, threads=len(_self.server_cpus)),
                                window_seconds=20, midpoint_monotonic=11,
                                complete=True, instances=instances,
                                load_layout=load_layout(_self.load_cpus, instances, cell.conns))

                provenance = dict(source="test", commit="0" * 40, sha256=sha256(binary))
                with mock.patch.object(Runner, "measure", measure), \
                     mock.patch(__name__ + ".measured_ratio", return_value="4:4"), \
                     mock.patch(__name__ + ".resolve_reference", return_value=(binary, provenance)), \
                     mock.patch(__name__ + ".accepted", return_value=True), \
                     mock.patch(__name__ + ".check_placement"), \
                     mock.patch.object(os, "sched_setaffinity"), \
                     mock.patch.dict(os.environ, {"GATE_QUIET_FILE": ""}), \
                     contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(main(args), 1)
                self.assertEqual(order, [(n, arm) for n in (1, 2, 4, 8) for arm in ORDER])
                result = json.loads((output / "results.json").read_text())
                row = result["cells"][0]
                self.assertEqual(result["verdict"], "FAIL")
                self.assertEqual(result["environment"]["load_instance_ceiling"], 8)
                self.assertNotIn("reason", row)  # no placement exception replaces measurement evidence
                self.assertIn("n=8: no higher-instance confirmation block", row["assessment"]["reasons"])

        def test_only_owned_children_are_stopped(self):
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                directory = Path(tmp)
                children = Children()
                outsider = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
                try:
                    child = children.start([sys.executable, "-c", "import time; time.sleep(60)"],
                                           directory / "child.log", directory)
                    children.close()
                    self.assertIsNotNone(child.poll())
                    self.assertIsNone(outsider.poll())
                finally:
                    children.close()
                    outsider.terminate()
                    outsider.wait(timeout=10)

        def test_build_abort_stops_only_pids_in_its_owned_session(self):
            children = Children()
            outsider = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
            build = None
            try:
                with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                    directory = Path(tmp)
                    pidfile = directory / "compiler.pid"
                    script = ("import os,subprocess,sys,time; from pathlib import Path; "
                              "p=subprocess.Popen([sys.executable,'-c','import time; time.sleep(60)']); "
                              f"pidfile=Path({str(pidfile)!r}); temporary=pidfile.with_suffix('.tmp'); "
                              "temporary.write_text(str(p.pid)); os.replace(temporary,pidfile); time.sleep(60)")
                    build = children.start([sys.executable, "-c", script], directory / "make.log", directory)
                    compiler_pid = wait_pidfile(pidfile, time.monotonic() + 5)
                    stop_build(build)
                    self.assertIsNotNone(build.poll())
                    self.assertIsNone(outsider.poll())
                    # A killed grandchild may remain a zombie until PID 1 reaps it; it cannot do
                    # CPU work. Check that state without ever discovering a process by its argv.
                    # The child must STOP; whether it is caught as a zombie (Z) or already fully
                    # reaped (X, or the status file gone) is a race this test does not control.
                    # Under the gate's 12 parallel slots the reap wins often enough that asserting
                    # Z alone is flaky -- it failed there on 2026-09-12 while passing standalone.
                    wait_stopped(compiler_pid, time.monotonic() + 5)
            finally:
                if build and build.poll() is None:
                    stop_build(build)
                children.close()
                outsider.terminate()
                outsider.wait(timeout=10)

        def test_pidfile_empty_window_rejects_read_once_but_waits_for_publication(self):
            with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
                pidfile = Path(tmp) / "compiler.pid"
                # Hold the empty file until BOTH readers have sampled it. The pipe
                # handshake prevents scheduler delays from silently disarming this
                # counterexample; the child then widens the window by 75 ms.
                script = ("import os,sys,time; from pathlib import Path; "
                          "pidfile=Path(sys.argv[1]); pidfile.touch(); "
                          "assert sys.stdin.buffer.read(1)==b'P'; time.sleep(.075); "
                          "temporary=pidfile.with_suffix('.tmp'); "
                          "temporary.write_text(str(os.getpid())); os.replace(temporary,pidfile)")
                child = subprocess.Popen([sys.executable, "-c", script, str(pidfile)],
                                         stdin=subprocess.PIPE, start_new_session=True)
                try:
                    deadline = time.monotonic() + 5
                    while True:
                        try:
                            self.assertEqual(pidfile.read_text(), "")
                            break
                        except FileNotFoundError:
                            remaining = deadline - time.monotonic()
                            self.assertGreater(remaining, 0, "child never opened the empty PID window")
                            time.sleep(min(.01, remaining))
                    # This IS the pre-fix read-once behaviour, on the same child.
                    with self.assertRaises(ValueError):
                        int(pidfile.read_text())
                    read_text = Path.read_text
                    released = False

                    def read_and_release(path, *args, **kwargs):
                        nonlocal released
                        value = read_text(path, *args, **kwargs)
                        if path == pidfile and not released:
                            self.assertEqual(value, "", "fixed reader missed the empty window")
                            released = True
                            child.stdin.write(b"P")
                            child.stdin.flush()
                        return value

                    with mock.patch.object(Path, "read_text", read_and_release):
                        self.assertEqual(wait_pidfile(pidfile, deadline), child.pid)
                    self.assertTrue(released)
                    self.assertEqual(child.wait(timeout=max(.001, deadline - time.monotonic())), 0)
                finally:
                    child.stdin.close()
                    if child.poll() is None:
                        child.kill()
                    child.wait(timeout=5)

        def test_pidfile_wait_requires_a_complete_integer_before_deadline(self):
            path = mock.Mock()
            path.read_text.side_effect = [FileNotFoundError(), "", "partial", "123\n"]
            with mock.patch.object(time, "sleep"):
                self.assertEqual(wait_pidfile(path, time.monotonic() + 5), 123)
            for unreadable in (FileNotFoundError(), "", "partial"):
                with self.subTest(value=unreadable):
                    path.read_text.side_effect = (unreadable if isinstance(unreadable, Exception)
                                                 else None)
                    path.read_text.return_value = unreadable
                    with mock.patch.object(time, "monotonic", return_value=5), \
                         self.assertRaisesRegex(AssertionError, "complete PID"):
                        wait_pidfile(path, 5)

        def test_stopped_child_can_be_reaped_at_any_read(self):
            for gone in (FileNotFoundError, ProcessLookupError):
                with self.subTest(error=gone.__name__), \
                     mock.patch.object(Path, "read_text", side_effect=["123 (child) R", gone()]), \
                     mock.patch.object(time, "sleep"):
                    wait_stopped(123, time.monotonic() + 5)
            with mock.patch.object(Path, "read_text", return_value="123 (child) R"), \
                 mock.patch.object(time, "monotonic", return_value=5), \
                 self.assertRaisesRegex(AssertionError, "did not stop"):
                wait_stopped(123, 5)

    from ttlcell_test import suite as ttlcell_suite
    from dbdefault import suite as dbdefault_suite
    suite = unittest.TestSuite((unittest.defaultTestLoader.loadTestsFromTestCase(ABBA),
                                ttlcell_suite(sys.modules[__name__]), dbdefault_suite(sys.modules[__name__])))
    return 0 if unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful() else 1


if __name__ == "__main__":
    args = parse_args()
    if args.self_test:
        import contextlib
        from unittest import mock
        from load_calibration import self_test as calibration_self_test
        from abba_binaries import self_test as binaries_self_test
        # Guard the default AND configured live candidates even when an individual
        # fixture clears the environment. A warm build must not mask a missing stub.
        live_candidates = {os.path.abspath(ROOT / "build/tomokv"), os.path.abspath(args.candidate)}
        live_candidates.update(os.path.abspath(os.environ[name]) for name in
                               ("GATE_CANDIDATE_BINARY", "GATE_ABBA_CANDIDATE") if os.getenv(name))
        live_probes = []

        def guard_candidate_access(operation):
            def checked(path, *positional, **keywords):
                if os.path.abspath(path) in live_candidates:
                    reason = f"self-test probed live candidate {path}; use a temporary executable fixture"
                    live_probes.append(reason)
                    raise AssertionError(reason)
                return operation(path, *positional, **keywords)
            return checked

        with contextlib.ExitStack() as guards:
            for owner, name in ((Path, "stat"), (Path, "open"), (os, "access")):
                guards.enter_context(mock.patch.object(owner, name, guard_candidate_access(getattr(owner, name))))
            rc = max(self_test(), saturation_self_test(), calibration_self_test(), binaries_self_test())
        # main() records exceptions as failed reports; a test expecting some other
        # failure must not swallow a forbidden probe and make this control green.
        if live_probes:
            print("SELF-TEST FAIL: " + "\n".join(live_probes), file=sys.stderr)
            rc = 1
        sys.exit(rc)
    sys.exit(main(args))
