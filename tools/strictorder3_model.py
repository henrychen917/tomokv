#!/usr/bin/env python3
"""Finite, explicit-state STRICTORDER3 execution and independent axiom model.

No server imports, sockets, dependencies, or measurements. See --help and the
checked-in report for the scope of the abstraction. Every non-stuttering order
of enabled transitions is explored, modulo equality of the full model state.
A state limit is an INCOMPLETE run, never an unreachability proof.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import dataclasses
import hashlib
import gzip
import itertools
import json
import os
from pathlib import Path
import sys
import time
from typing import NamedTuple

NONE = -999
MODES = ("DEFAULT", "PWT_DECIDED", "IOP")
READ_MODES = ("BUNDLE", "MGET-1", "STRICT-READ", "SLOT-MARKER", "FIXED-CUT")
# Who waits behind a write the IOP gate deferred at its owner (R6).
#   connection: only the same connection's younger tasks on that key (older_same_key /
#               predecessors_pending). This is the rule at 504a9967e1 (strict_poll.inc:313-332
#               walks only the task's own chain) and this model's behaviour before the switch.
#   any:        in addition, every task of ANOTHER connection on that key that reaches the owner
#               while the write is deferred waits until it has been applied.
#   any-reads:  as any, but only other connections' reads (GET, MGET fragments) wait; their writes,
#               including read-modify-writes and group fragments, pass. A liveness probe only.
R6_RULES = ("connection", "any", "any-reads")
# STRICT7GATE: the IOP write gate's rule for a write W2 whose pipeline predecessor W1 is a write.
#   G:                 today's rule: W1 performed (applied with X(W1) <= M).
#   GPRIME:            G, except that a versioned group write (an MSET: every effect a version that
#                      draws its ticket at decision) whose predecessor is also a versioned group write
#                      passes once that predecessor is APPLIED (decided), without M >= X(W1).
#   GPRIME_NC_EARLY:   negative-control: such a W2 passes at once, so it may draw before W1 applies.
#   GPRIME_NC_INPLACE: negative-control: the applied rule also admits a successor that is not a
#                      versioned group write (an in-place SET/INCR, a plain version) of an MSET.
GATE_RULES = ("G", "GPRIME", "GPRIME_NC_EARLY", "GPRIME_NC_INPLACE")
# STRICTFIX8: what a path "raw" read (the strict engine's SCAN and MEMORY USAGE) returns.
#   slot: the physical table slot, i.e. the newest applied version whatever its ticket and M (the
#         engine up to e8d700379c);
#   cut:  the version the read's cut resolves, exactly as an owner read (the strictfix8 engine:
#         FlatStore::atomic_scan_visible / atomic_scan_side_keys / atomic_resident_visible).
RAW_READS = ("slot", "cut")


@dataclasses.dataclass(frozen=True)
class Command:
    name: str
    pipe: int
    kind: str
    keys: tuple[str, ...]
    values: tuple[int, ...] = ()
    wait: tuple[str, ...] = ()
    path: str = "owner"

    @property
    def writes(self):
        return self.kind in ("SET", "MSET", "INCR")

    @property
    def reads(self):
        return self.kind in ("GET", "MGET", "INCR")


@dataclasses.dataclass(frozen=True)
class Case:
    name: str
    commands: tuple[Command, ...]
    verdict: str = "FORBID"
    reads: tuple[tuple[str, str, int], ...] = ()
    final: tuple[tuple[str, int], ...] = ()
    coherence: tuple[tuple[str, str, str], ...] = ()
    versioned: tuple[str, ...] = ()
    owners: tuple[tuple[str, int], ...] = ()
    producers: tuple[tuple[int, int], ...] = ()
    note: str = ""
    inplace_groups: bool = False  # ideal simultaneous in-place unit control only


def C(name, pipe, kind, keys, values=(), wait=(), path="owner"):
    if isinstance(keys, str):
        keys = tuple(keys.split())
    if isinstance(values, int):
        values = (values,)
    if isinstance(wait, str):
        wait = (wait,)
    return Command(name, pipe, kind, tuple(keys), tuple(values), tuple(wait), path)


def suite():
    mp = (C("a1", 0, "SET", "a", 1), C("b1", 0, "SET", "b", 1),
          C("rb", 1, "GET", "b"), C("ra", 1, "GET", "a", wait="rb"))
    cases = [
        Case("MP", mp, reads=(("rb", "b", 1), ("ra", "a", 0))),
        Case("MP+overwrite", (
            C("a1", 0, "SET", "a", 1), C("b1", 0, "SET", "b", 1),
            C("b2", 1, "SET", "b", 2), C("rb", 2, "GET", "b"),
            C("ra", 2, "GET", "a", wait="rb")),
            reads=(("rb", "b", 2), ("ra", "a", 0)), coherence=(("b", "b1", "b2"),)),
        Case("WRC", (C("x1", 0, "SET", "x", 1), C("rx", 1, "GET", "x"),
            C("y1", 1, "SET", "y", 1, wait="rx"), C("ry", 2, "GET", "y"),
            C("rx0", 2, "GET", "x", wait="ry")),
            reads=(("rx", "x", 1), ("ry", "y", 1), ("rx0", "x", 0))),
        Case("ISA2", (C("x1", 0, "SET", "x", 1), C("y1", 0, "SET", "y", 1),
            C("ry", 1, "GET", "y"), C("z1", 1, "SET", "z", 1, wait="ry"),
            C("rz", 2, "GET", "z"), C("rx", 2, "GET", "x", wait="rz")),
            reads=(("ry", "y", 1), ("rz", "z", 1), ("rx", "x", 0))),
        Case("out-of-band", (C("a1", 0, "SET", "a", 1),
            C("ra", 1, "GET", "a", wait="a1")), reads=(("ra", "a", 0),)),
        Case("cross-connection-CoRR", (C("a1", 0, "SET", "a", 1),
            C("r1", 1, "GET", "a"), C("r0", 2, "GET", "a", wait="r1")),
            reads=(("r1", "a", 1), ("r0", "a", 0))),
        Case("cross-connection-RYOW", (C("a1", 0, "SET", "a", 1),
            C("ra", 1, "GET", "a", wait="a1")), reads=(("ra", "a", 0),)),
        Case("same-connection-RYOW", (C("a1", 0, "SET", "a", 1),
            C("ra", 0, "GET", "a")), reads=(("ra", "a", 0),)),
        Case("SB-waits", (C("x1", 0, "SET", "x", 1), C("ry", 0, "GET", "y", wait="x1"),
            C("y1", 1, "SET", "y", 1), C("rx", 1, "GET", "x", wait="y1")),
            reads=(("ry", "y", 0), ("rx", "x", 0))),
        # IRIW inherently needs four pipelines; this is the deliberate exception
        # to the ordinary <=3 x <=3 litmus bound, not an OOB edge in disguise.
        Case("IRIW-waits", (C("x1", 0, "SET", "x", 1), C("y1", 1, "SET", "y", 1),
            C("rx1", 2, "GET", "x"), C("ry0", 2, "GET", "y", wait="rx1"),
            C("ry1", 3, "GET", "y"), C("rx0", 3, "GET", "x", wait="ry1")),
            reads=(("rx1", "x", 1), ("ry0", "y", 0), ("ry1", "y", 1), ("rx0", "x", 0))),
        Case("2+2W", (C("x1", 0, "SET", "x", 1), C("y2", 0, "SET", "y", 2),
            C("y1", 1, "SET", "y", 1), C("x2", 1, "SET", "x", 2)),
            final=(("x", 1), ("y", 1))),
        Case("2+2W-read-holds", (C("x1", 0, "SET", "x", 1), C("y2", 0, "SET", "y", 2),
            C("rx", 0, "GET", "x"), C("y1", 1, "SET", "y", 1),
            C("x2", 1, "SET", "x", 2), C("ry", 1, "GET", "y")),
            final=(("x", 1), ("y", 1)), note="Third commands expose completion-cycle client deadlock."),
        Case("R", (C("x1", 0, "SET", "x", 1), C("y1", 0, "SET", "y", 1),
            C("y2", 1, "SET", "y", 2), C("rx", 1, "GET", "x", wait="y2")),
            reads=(("rx", "x", 0),), coherence=(("y", "y1", "y2"),)),
        Case("S", (C("x2", 0, "SET", "x", 2), C("y1", 0, "SET", "y", 1),
            C("ry", 1, "GET", "y"), C("x1", 1, "SET", "x", 1, wait="ry")),
            reads=(("ry", "y", 1),), final=(("x", 2),)),
        Case("MP-pipelined", mp[:3] + (C("ra", 1, "GET", "a"),), "ALLOW",
            reads=(("rb", "b", 1), ("ra", "a", 0))),
        Case("SB-pipelined", (C("x1", 0, "SET", "x", 1), C("ry", 0, "GET", "y"),
            C("y1", 1, "SET", "y", 1), C("rx", 1, "GET", "x")), "ALLOW",
            reads=(("ry", "y", 0), ("rx", "x", 0))),
        Case("LB-pipelined", (C("rx", 0, "GET", "x"), C("y1", 0, "SET", "y", 1),
            C("ry", 1, "GET", "y"), C("x1", 1, "SET", "x", 1)), "ALLOW",
            reads=(("rx", "x", 1), ("ry", "y", 1))),
        Case("MGET-b-a", (C("a1", 0, "SET", "a", 1), C("b1", 0, "SET", "b", 1),
            C("r", 1, "MGET", "b a")), reads=(("r", "b", 1), ("r", "a", 0))),
        Case("torn-MSET", (C("ab", 0, "MSET", "a b", (1, 1)), C("r", 1, "MGET", "a b")),
            reads=(("r", "a", 1), ("r", "b", 0))),
        Case("INCR-reveal", (C("x1", 0, "SET", "x", 1), C("y1", 0, "SET", "y", 1),
            C("inc", 1, "INCR", "y"), C("rx", 1, "GET", "x", wait="inc")),
            reads=(("inc", "y", 1), ("rx", "x", 0))),
        Case("INCR-2+2W", (C("ix0", 0, "INCR", "x"), C("iy0", 0, "INCR", "y"),
            C("iy1", 1, "INCR", "y"), C("ix1", 1, "INCR", "x")),
            reads=(("ix0", "x", 1), ("iy0", "y", 0), ("iy1", "y", 1), ("ix1", "x", 0))),
        Case("3x3-chain", (C("a1", 0, "SET", "a", 1), C("b1", 0, "SET", "b", 1),
            C("c1", 0, "SET", "c", 1), C("rc", 1, "GET", "c", wait="c1"),
            C("b2", 1, "SET", "b", 2, wait="rc"), C("a2", 1, "SET", "a", 2),
            C("rb", 2, "GET", "b", wait="a2"), C("ra", 2, "GET", "a", wait="rb"),
            C("rc2", 2, "GET", "c", wait="ra")),
            reads=(("rb", "b", 2), ("ra", "a", 0)), note="Nine-command bound exercise."),
    ]
    by_name = {c.name: c for c in cases}
    for name, keys in (("MP", ("a",)), ("out-of-band", ("a",)),
                       ("cross-connection-RYOW", ("a",)), ("SB-waits", ("x", "y")),
                       ("INCR-reveal", ("y",)), ("torn-MSET", ("a", "b")),
                       ("MGET-b-a", ("a",)), ("WRC", ("x", "y")),
                       ("IRIW-waits", ("x", "y")), ("same-connection-RYOW", ("a",))):
        cases.append(dataclasses.replace(by_name[name], name=name + "-MVCC", versioned=keys))
    # A newest-version RMW can reveal an unperformed foreign version in DEFAULT.
    wrc_rmw = (C("x1", 0, "SET", "x", 1), C("ix", 1, "INCR", "x"),
               C("y1", 1, "SET", "y", 1, wait="ix"), C("ry", 2, "GET", "y"),
               C("rx", 2, "GET", "x", wait="ry"))
    cases.append(Case("WRC-RMW-MVCC", wrc_rmw,
        reads=(("ix", "x", 1), ("ry", "y", 1), ("rx", "x", 0)), versioned=("x",)))
    cases.extend((
        dataclasses.replace(by_name["MP-pipelined"], name="MP-pipelined-MVCC-b", versioned=("b",),
            note="Publication cuts impose extra read order absent from A1-A3."),
        dataclasses.replace(by_name["LB-pipelined"], name="LB-pipelined-MVCC", versioned=("x", "y"),
            note="Both early read cuts exclude the later cross-pipeline writes."),
        dataclasses.replace(by_name["SB-pipelined"], name="SB-pipelined-MVCC", versioned=("x", "y")),
        dataclasses.replace(by_name["INCR-2+2W"], name="INCR-2+2W-MVCC", versioned=("x", "y")),
        Case("MSET-MP", (C("ac", 0, "MSET", "a c", (1, 1)), C("b1", 0, "SET", "b", 1),
            C("rb", 1, "GET", "b"), C("ra", 1, "GET", "a", wait="rb")),
            reads=(("rb", "b", 1), ("ra", "a", 0)), versioned=("a", "c")),
        dataclasses.replace(by_name["torn-MSET"], name="atomic-inplace-group", inplace_groups=True,
            note="Ideal atomic in-place decision control, not the version-record MSET path."),
        dataclasses.replace(by_name["torn-MSET"], name="torn-MSET-mixed", versioned=("a",),
            note="MSET promotes both members to records and gives them one commit epoch."),
        Case("MSET-local-refusal", (C("ab", 0, "MSET", "a b", (1, 1)),
            C("ra", 1, "GET", "a", wait="ab", path="local")),
            reads=(("ra", "a", 0),), note="Initially in-place key acquires records before local serve."),
        Case("MGET-one-instant-gap", (C("r", 0, "MGET", "a b"), C("a1", 0, "SET", "a", 1),
            C("ra", 1, "GET", "a"), C("b1", 1, "SET", "b", 1, wait="ra")),
            reads=(("r", "a", 0), ("r", "b", 1), ("ra", "a", 1)),
            note="Binding ONE-instant forbids this; A1-A3 omit the internal fr edge r->a1 and admit it."),
        Case("MGET-retry-CoRR", (C("a1", 0, "SET", "a", 1),
            C("r1", 1, "MGET", "a b"), C("r2", 1, "GET", "a")),
            reads=(("r1", "a", 1), ("r2", "a", 0)), versioned=("a",),
            note="An older MGET refreshes its cut but the queued GET retains its parse-time cut."),
        Case("MGET-retry-CoRR-local", (C("a1", 0, "SET", "a", 1),
            C("r1", 1, "MGET", "a b"), C("r2", 1, "GET", "a", path="local")),
            reads=(("r1", "a", 1), ("r2", "a", 0)), versioned=("a",),
            note="Read-local refuses records and takes the same stale owner-cut fallback."),
        dataclasses.replace(by_name["MP"], name="MP-one-owner", owners=(("a", 0), ("b", 0)),
            note="Arbitrary owner-local parking permits bypass even inside one FIFO lane."),
        dataclasses.replace(by_name["MP"], name="MP-shared-producer", producers=((0, 0), (1, 0)),
            note="Two pipelines share producer/owner FIFO lanes; publication order is explicit."),
    ))
    # Force read-local refusal/fallback on records as well as ordinary local reads.
    for name in ("MP", "MP-MVCC", "same-connection-RYOW", "same-connection-RYOW-MVCC"):
        original = next(c for c in cases if c.name == name)
        cases.append(dataclasses.replace(original, name=name + "-local",
            commands=tuple(dataclasses.replace(c, path="local") if c.kind == "GET" else c
                           for c in original.commands)))
    return cases


def generated_2x2():
    """All 2-pipeline x 2-command GET/SET programs over a,b, four fence
    choices, and all storage assignments (duplicates for absent keys removed).
    This is bounded program generation, in addition to exhaustive scheduling.
    """
    alphabet = (("GET", "a"), ("GET", "b"), ("SET", "a"), ("SET", "b"))
    serial = 0
    for kinds in itertools.product(alphabet, repeat=4):
        keys = sorted({key for _, key in kinds})
        for fences in range(4):
            for storage in range(1 << len(keys)):
                ops = []
                for i, (kind, key) in enumerate(kinds):
                    wait = (f"c{i - 1}",) if i % 2 and fences & (1 << (i // 2)) else ()
                    ops.append(C(f"c{i}", i // 2, kind, key, i + 1 if kind == "SET" else (), wait))
                versioned = tuple(k for j, k in enumerate(keys) if storage & (1 << j))
                yield Case(f"generated-2x2-{serial:04d}", tuple(ops), "CHECK", versioned=versioned)
                serial += 1


def generated_mget_2x2():
    """Every 2x2 program with exactly one MGET(a,b) and three single-key
    GET/SETs: 4 positions x 4^3 other commands x 4 fences x 4 storage = 4096.
    """
    alphabet = (("GET", "a"), ("GET", "b"), ("SET", "a"), ("SET", "b"))
    serial = 0
    for pos in range(4):
        for others in itertools.product(alphabet, repeat=3):
            kinds = others[:pos] + (("MGET", "a b"),) + others[pos:]
            for fences in range(4):
                for storage in range(4):
                    ops = []
                    for i, (kind, key) in enumerate(kinds):
                        wait = (f"c{i - 1}",) if i % 2 and fences & (1 << (i // 2)) else ()
                        ops.append(C(f"c{i}", i // 2, kind, key, i + 1 if kind == "SET" else (), wait))
                    versioned = tuple(k for j, k in enumerate(("a", "b")) if storage & (1 << j))
                    yield Case(f"generated-mget-2x2-{serial:04d}", tuple(ops), "CHECK", versioned=versioned)
                    serial += 1


def generated_rmw_2x2():
    """Every 2x2 program over GET/SET/INCR on a or b, MGET(a,b) and MSET(a,b) that contains at
    least one INCR or MSET (the GET/SET/MGET-only programs are the two families above): the
    read-modify-write and multi-owner group overtakers and deferred writes R6 is about. Four
    fence choices and every storage assignment of the keys used (MSET installs records anyway).
    """
    alphabet = (("GET", "a"), ("GET", "b"), ("SET", "a"), ("SET", "b"),
                ("INCR", "a"), ("INCR", "b"), ("MGET", "a b"), ("MSET", "a b"))
    serial = 0
    for kinds in itertools.product(alphabet, repeat=4):
        if not any(kind in ("INCR", "MSET") for kind, _ in kinds):
            continue
        keys = sorted({key for _, keyset in kinds for key in keyset.split()})
        for fences in range(4):
            for storage in range(1 << len(keys)):
                ops = []
                for i, (kind, key) in enumerate(kinds):
                    wait = (f"c{i - 1}",) if i % 2 and fences & (1 << (i // 2)) else ()
                    values = (i + 1,) * len(key.split()) if kind in ("SET", "MSET") else ()
                    ops.append(C(f"c{i}", i // 2, kind, key, values, wait))
                versioned = tuple(k for j, k in enumerate(keys) if storage & (1 << j))
                yield Case(f"generated-rmw-2x2-{serial:05d}", tuple(ops), "CHECK", versioned=versioned)
                serial += 1


def r6_cases():
    """Programs aimed at R6 itself: wait cycles through a write the gate deferred at its owner.
    CHECK: every schedule must finish with no axiom violation and no oracle-only execution."""
    cases = [
        # Two-write crossing: the deferred second writes are the R6 targets (also suite 2+2W).
        Case("R6-2+2W", (C("x1", 0, "SET", "x", 1), C("y2", 0, "SET", "y", 2),
            C("y1", 1, "SET", "y", 1), C("x2", 1, "SET", "x", 2)), "CHECK"),
        # Read followers: a foreign read queued behind a deferred write delays its own younger
        # same-key write (connection R6), whose successor is the other deferred write.
        Case("R6-read-cycle", (C("ra", 0, "GET", "a"), C("wa", 0, "SET", "a", 1), C("tb", 0, "SET", "b", 2),
            C("rb", 1, "GET", "b"), C("wb", 1, "SET", "b", 3), C("ta", 1, "SET", "a", 4)), "CHECK"),
        # The same with a multi-key read's collect fragment as the queued follower.
        Case("R6-MGET-read-cycle", (C("r", 0, "MGET", "a b"), C("wa", 0, "SET", "a", 1),
            C("tb", 0, "SET", "b", 2), C("rb", 1, "GET", "b"), C("wb", 1, "SET", "b", 3),
            C("ta", 1, "SET", "a", 4)), "CHECK"),
        # A read-modify-write and a multi-owner group as the queued followers.
        Case("R6-INCR-cycle", (C("ia", 0, "INCR", "a"), C("tb", 0, "SET", "b", 2),
            C("ib", 1, "INCR", "b"), C("ta", 1, "SET", "a", 4)), "CHECK"),
        Case("R6-MSET-cycle", (C("ab", 0, "MSET", "a b", (1, 1)), C("tc", 0, "SET", "c", 2),
            C("rc", 1, "GET", "c"), C("cd", 1, "MSET", "c d", (3, 3)), C("ta", 1, "SET", "a", 4)), "CHECK"),
        # Three connections, one deferred write each.
        Case("R6-3-write-cycle", (C("a1", 0, "SET", "a", 1), C("b1", 0, "SET", "b", 1),
            C("b2", 1, "SET", "b", 2), C("c2", 1, "SET", "c", 2),
            C("c3", 2, "SET", "c", 3), C("a3", 2, "SET", "a", 3)), "CHECK"),
        # Overtaking that must stay invisible: P1's write and read pass P0's deferred a1, then
        # observe through a reply chain. Litmus R / MP shapes with the overtaker on the hot key.
        Case("R6-overtake-R", (C("c1", 0, "SET", "c", 1), C("a1", 0, "SET", "a", 1),
            C("a2", 1, "SET", "a", 2), C("rc", 1, "GET", "c", wait="a2")),
            reads=(("rc", "c", 0),), coherence=(("a", "a1", "a2"),)),
        Case("R6-overtake-MP", (C("c1", 0, "SET", "c", 1), C("a1", 0, "SET", "a", 1),
            C("ra", 1, "GET", "a"), C("rc", 1, "GET", "c", wait="ra")),
            reads=(("ra", "a", 1), ("rc", "c", 0))),
        Case("R6-overtake-INCR", (C("c1", 0, "SET", "c", 1), C("a1", 0, "SET", "a", 1),
            C("ia", 1, "INCR", "a"), C("rc", 1, "GET", "c", wait="ia")),
            reads=(("ia", "a", 1), ("rc", "c", 0))),
        Case("R6-overtake-MSET", (C("c1", 0, "SET", "c", 1), C("a1", 0, "SET", "a", 1),
            C("ab", 1, "MSET", "a b", (2, 2)), C("rc", 1, "GET", "c", wait="ab")),
            reads=(("rc", "c", 0),), coherence=(("a", "a1", "ab"),)),
        Case("R6-overtake-MGET", (C("c1", 0, "SET", "c", 1), C("a1", 0, "SET", "a", 1),
            C("r", 1, "MGET", "a b"), C("rc", 1, "GET", "c", wait="r")),
            reads=(("r", "a", 1), ("rc", "c", 0))),
        # The deferred write's own follower must still see it (RYOW behind a deferred write),
        # with a foreign write overtaking between them.
        Case("R6-follower-RYOW", (C("c1", 0, "SET", "c", 1), C("a1", 0, "SET", "a", 1),
            C("ra", 0, "GET", "a"), C("a2", 1, "SET", "a", 2)),
            reads=(("ra", "a", 0),)),
    ]
    for name in ("R6-overtake-R", "R6-overtake-MP", "R6-overtake-INCR", "R6-overtake-MGET",
                 "R6-follower-RYOW"):
        original = next(c for c in cases if c.name == name)
        cases.append(dataclasses.replace(original, name=name + "-MVCC", versioned=("a", "c")))
    return cases


def gprime_cases():
    """STRICT7GATE: programs whose writer pipeline issues two versioned group writes back to back
    (W1 = MSET a c, W2 = MSET b d, disjoint keys, so R6 never holds W2), observed through every
    read path the model has. Under G' W2 may apply (decide, draw X2) while M < X1. The mixed rows
    put a non-group successor behind the MSET: G' must not admit it (GPRIME_NC_INPLACE does)."""
    w1, w2 = C("w1", 0, "MSET", "a c", (1, 1)), C("w2", 0, "MSET", "b d", (1, 1))
    cases = [
        Case("G1-MP", (w1, w2, C("rb", 1, "GET", "b"), C("ra", 1, "GET", "a", wait="rb")),
             reads=(("rb", "b", 1), ("ra", "a", 0))),
        Case("G1-MP-local", (w1, w2, C("rb", 1, "GET", "b", path="local"),
             C("ra", 1, "GET", "a", wait="rb", path="local")),
             reads=(("rb", "b", 1), ("ra", "a", 0))),
        Case("G1-MP-second-key", (w1, w2, C("rd", 1, "GET", "d"), C("rc", 1, "GET", "c", wait="rd")),
             reads=(("rd", "d", 1), ("rc", "c", 0))),
        Case("G1-MGET-b-a", (w1, w2, C("r", 1, "MGET", "b a")), reads=(("r", "b", 1), ("r", "a", 0))),
        Case("G1-MGET-d-c", (w1, w2, C("r", 1, "MGET", "d c")), reads=(("r", "d", 1), ("r", "c", 0))),
        Case("G1-torn-W2", (w1, w2, C("r", 1, "MGET", "b d")), reads=(("r", "b", 1), ("r", "d", 0))),
        Case("G1-hand-off", (w1, w2, C("ra", 1, "GET", "a", wait="w2")), reads=(("ra", "a", 0),)),
        Case("G1-hand-off-MGET", (w1, w2, C("r", 1, "MGET", "a c", wait="w2")),
             reads=(("r", "a", 0),)),
        Case("G1-RYOW-a", (w1, w2, C("ra", 0, "GET", "a")), reads=(("ra", "a", 0),)),
        Case("G1-RYOW-b", (w1, w2, C("rb", 0, "GET", "b")), reads=(("rb", "b", 0),)),
        Case("G1-RYOW-MGET", (w1, w2, C("r", 0, "MGET", "b a")), reads=(("r", "a", 0),)),
        Case("G1-MP-overwrite", (w1, w2, C("b2", 1, "SET", "b", 2), C("rb", 2, "GET", "b"),
             C("ra", 2, "GET", "a", wait="rb")),
             reads=(("rb", "b", 2), ("ra", "a", 0)), coherence=(("b", "w2", "b2"),)),
        Case("G1-INCR-reveal", (w1, w2, C("inc", 1, "INCR", "b"), C("ra", 1, "GET", "a", wait="inc")),
             reads=(("inc", "b", 1), ("ra", "a", 0))),
        Case("G1-R", (w1, w2, C("b2", 1, "SET", "b", 2), C("ra", 1, "GET", "a", wait="b2")),
             reads=(("ra", "a", 0),), coherence=(("b", "w2", "b2"),)),
        Case("G1-R-MSET", (w1, w2, C("bx", 1, "MSET", "b x", (2, 2)), C("ra", 1, "GET", "a", wait="bx")),
             reads=(("ra", "a", 0),), coherence=(("b", "w2", "bx"),)),
        Case("G1-S", (C("w1", 0, "MSET", "a c", (2, 2)), w2, C("rb", 1, "GET", "b"),
             C("a1", 1, "SET", "a", 1, wait="rb")), reads=(("rb", "b", 1),), final=(("a", 2),)),
        Case("G1-WRC", (w1, w2, C("rb", 1, "GET", "b"), C("e1", 1, "SET", "e", 1, wait="rb"),
             C("re", 2, "GET", "e"), C("ra", 2, "GET", "a", wait="re")),
             reads=(("rb", "b", 1), ("re", "e", 1), ("ra", "a", 0))),
        Case("G1-WRC-RMW", (w1, w2, C("ib", 1, "INCR", "b"), C("e1", 1, "SET", "e", 1, wait="ib"),
             C("re", 2, "GET", "e"), C("ra", 2, "GET", "a", wait="re")),
             reads=(("ib", "b", 1), ("re", "e", 1), ("ra", "a", 0))),
        Case("G1-ISA2", (w1, w2, C("rb", 1, "GET", "b"), C("ex", 1, "MSET", "e x", (1, 1), wait="rb"),
             C("re", 2, "GET", "e"), C("ra", 2, "GET", "a", wait="re")),
             reads=(("rb", "b", 1), ("re", "e", 1), ("ra", "a", 0))),
        Case("G1-SB-waits", (w1, C("w2", 0, "MSET", "b d", (1, 1)), C("re", 0, "GET", "e", wait="w2"),
             C("e1", 1, "SET", "e", 1), C("rb", 1, "GET", "b", wait="e1")),
             reads=(("re", "e", 0), ("rb", "b", 0))),
        # IRIW needs four pipelines; one-key groups keep it inside the default state bound.
        Case("G1-IRIW", (C("w1", 0, "MSET", "c", (1,)), C("w2", 0, "MSET", "b", (1,)),
             C("x1", 1, "SET", "x", 1),
             C("rb", 2, "GET", "b"), C("rx0", 2, "GET", "x", wait="rb"),
             C("rx", 3, "GET", "x"), C("rb0", 3, "GET", "b", wait="rx")),
             reads=(("rb", "b", 1), ("rx0", "x", 0), ("rx", "x", 1), ("rb0", "b", 0))),
        Case("G1-IRIW-W1", (C("w1", 0, "MSET", "a", (1,)), C("w2", 0, "MSET", "b", (1,)),
             C("rb", 1, "GET", "b"), C("ra0", 1, "GET", "a", wait="rb"),
             C("ra", 2, "GET", "a"), C("rb0", 2, "GET", "b", wait="ra")),
             reads=(("rb", "b", 1), ("ra0", "a", 0))),
        Case("G1-2+2W", (w1, C("w2", 0, "MSET", "b d", (2, 2)), C("b1", 1, "MSET", "b e", (1, 1)),
             C("a2", 1, "MSET", "a f", (2, 2))), final=(("a", 1), ("b", 1))),
        Case("G1-2+2W-plain", (w1, C("w2", 0, "MSET", "b d", (2, 2)), C("b1", 1, "SET", "b", 1),
             C("a2", 1, "SET", "a", 2)), final=(("a", 1), ("b", 1))),
        Case("G1-same-key-CoRR", (C("w1", 0, "MSET", "a c", (1, 1)), C("w2", 0, "MSET", "a d", (2, 2)),
             C("r1", 1, "GET", "a"), C("r2", 1, "GET", "a", wait="r1")),
             reads=(("r1", "a", 2), ("r2", "a", 1))),
        Case("G1-same-key-final", (C("w1", 0, "MSET", "a c", (1, 1)), C("w2", 0, "MSET", "a d", (2, 2)),
             C("ra", 1, "GET", "a")), final=(("a", 1),)),
        Case("G1-chain3", (w1, w2, C("w3", 0, "MSET", "e x", (1, 1)), C("re", 1, "GET", "e"),
             C("ra", 1, "GET", "a", wait="re")), reads=(("re", "e", 1), ("ra", "a", 0))),
        # Mixed: the successor is not a versioned group write; G' must keep today's G for it.
        Case("G1-mixed-SET", (w1, C("b1", 0, "SET", "b", 1), C("rb", 1, "GET", "b"),
             C("ra", 1, "GET", "a", wait="rb")), reads=(("rb", "b", 1), ("ra", "a", 0))),
        Case("G1-mixed-INCR", (w1, C("ib", 0, "INCR", "b"), C("rb", 1, "GET", "b"),
             C("ra", 1, "GET", "a", wait="rb")), reads=(("rb", "b", 1), ("ra", "a", 0))),
        Case("G1-mixed-SET-local", (w1, C("b1", 0, "SET", "b", 1), C("rb", 1, "GET", "b", path="local"),
             C("ra", 1, "GET", "a", wait="rb")), reads=(("rb", "b", 1), ("ra", "a", 0))),
        Case("G1-mixed-SET-first", (C("b1", 0, "SET", "b", 1), C("w2", 0, "MSET", "a c", (1, 1)),
             C("ra", 1, "GET", "a"), C("rb", 1, "GET", "b", wait="ra")),
             reads=(("ra", "a", 1), ("rb", "b", 0))),
    ]
    # The same programs with W1/W2's keys already holding versions (plain writes take the
    # versioned path; the read-local lane refuses every key).
    for name in ("G1-MP", "G1-MP-local", "G1-mixed-SET", "G1-mixed-SET-local", "G1-mixed-INCR",
                 "G1-INCR-reveal", "G1-MP-overwrite", "G1-S", "G1-2+2W-plain"):
        original = next(c for c in cases if c.name == name)
        cases.append(dataclasses.replace(original, name=name + "-MVCC", versioned=("a", "b")))
    return cases


def raw_cases():
    """STRICT7GATE: a reader of the physical table slot (path "raw": the strict engine's SCAN and
    MEMORY USAGE read the slot an atomic group's install exchanged, without resolving versions).
    raw-CoRR is the defect such a reader already has under G (it reveals a version above M);
    G1-MP-raw and G1-MGET-raw need G' (W2 applied while M < X1) and are the counterexample."""
    w1, w2 = C("w1", 0, "MSET", "a c", (1, 1)), C("w2", 0, "MSET", "b d", (1, 1))
    cases = [
        Case("raw-CoRR", (w1, C("r1", 1, "GET", "a", path="raw"), C("r0", 1, "GET", "a", wait="r1")),
             reads=(("r1", "a", 1), ("r0", "a", 0))),
        Case("G1-MP-raw", (w1, w2, C("rb", 1, "GET", "b", path="raw"), C("ra", 1, "GET", "a", wait="rb")),
             reads=(("rb", "b", 1), ("ra", "a", 0))),
        Case("G1-MP-raw-d", (w1, w2, C("rd", 1, "GET", "d", path="raw"), C("rc", 1, "GET", "c", wait="rd")),
             reads=(("rd", "d", 1), ("rc", "c", 0))),
        Case("G1-MGET-raw", (w1, w2, C("rb", 1, "GET", "b", path="raw"), C("r", 1, "MGET", "a c", wait="rb")),
             reads=(("rb", "b", 1), ("r", "a", 0))),
        # STRICTFIX8: a key with a visible version and a pending newer one (value 2 stands for the
        # erased state of a pending DEL group: the slot is empty while the cut sees value 1). A slot
        # read reports the pending state (SCAN misses the key, MEMORY USAGE nil), and the later cut
        # read returns the older value 1: the reads go backwards.
        Case("raw-CoRR-erase", (C("w0", 0, "MSET", "a c", (1, 1)),
                                C("w1", 0, "MSET", "a c", (2, 2), wait="w0"),
                                C("r1", 1, "GET", "a", path="raw", wait="w0"),
                                C("r0", 1, "GET", "a", wait="r1")),
             reads=(("r1", "a", 2), ("r0", "a", 1))),
    ]
    # The narrowest fix: the raw read's reply certified with the drawn sequence (rule R).
    for name in ("raw-CoRR", "G1-MP-raw", "G1-MP-raw-d", "G1-MGET-raw", "raw-CoRR-erase"):
        original = next(c for c in cases if c.name == name)
        cases.append(dataclasses.replace(original, name=name + "-cert", commands=tuple(
            dataclasses.replace(c, path="rawcert") if c.path == "raw" else c for c in original.commands)))
    return cases


def generated_gprime_2x2():
    """STRICT7GATE: the writer pipeline sends two writes back to back (no reply wait: the only
    shape in which the gate rule matters) from {MSET a c, MSET b d, SET a, SET b}; the observer
    pipeline sends two commands from {GET a, GET b, read-local GET a/b, MGET a b, INCR a/b,
    SET a/b, MSET a b}, with and without a reply wait between them, over every storage assignment
    of a and b (c and d are written only by MSET, which installs records anyway)."""
    writes = (("MSET", "a c"), ("MSET", "b d"), ("SET", "a"), ("SET", "b"))
    observers = (("GET", "a", "owner"), ("GET", "b", "owner"), ("GET", "a", "local"),
                 ("GET", "b", "local"), ("MGET", "a b", "owner"), ("INCR", "a", "owner"),
                 ("INCR", "b", "owner"), ("SET", "a", "owner"), ("SET", "b", "owner"),
                 ("MSET", "a b", "owner"))
    serial = 0
    for pair in itertools.product(writes, repeat=2):
        for obs in itertools.product(observers, repeat=2):
            kinds = [(k, keys, "owner") for k, keys in pair] + list(obs)
            used = sorted({key for _, keys, _ in kinds for key in keys.split()} & {"a", "b"})
            for fence in range(2):
                for storage in range(1 << len(used)):
                    ops = []
                    for i, (kind, keys, path) in enumerate(kinds):
                        wait = ("c2",) if i == 3 and fence else ()
                        values = (i + 1,) * len(keys.split()) if kind in ("SET", "MSET") else ()
                        ops.append(C(f"c{i}", i // 2, kind, keys, values, wait, path))
                    versioned = tuple(k for j, k in enumerate(used) if storage & (1 << j))
                    yield Case(f"generated-gprime-2x2-{serial:05d}", tuple(ops), "CHECK",
                               versioned=versioned)
                    serial += 1


class State(NamedTuple):
    sent: int
    replied: int
    ready: int
    prepared: int
    done: int
    epochs: tuple[int, ...]
    m: int
    co: tuple[tuple[int, ...], ...]
    rf: tuple[tuple[int, ...], ...]
    markers: tuple[tuple[int, ...], ...]
    validated: int
    attempts: tuple[int, ...]
    phase: tuple[int, ...]  # 0 collect; 1 validate; 2 claim fallback
    cuts: tuple[int, ...]
    lanes: tuple[tuple[int, ...], ...]
    ext: tuple[int, ...]  # ext[d] = bitset of delivery predecessors c
    fallback: int  # read-local commands that refused newly installed records
    activity: tuple[int, ...]  # strict owner invocation counts, by owner/command
    blockers: tuple[int, ...]  # per task: foreign deferred writes it queued behind (R6 any)


def put(values, index, value):
    return values[:index] + (value,) + values[index + 1:]


def cycle(edges):
    """Return a concrete cycle, not merely a boolean graph verdict."""
    graph = {}
    for a, b in edges:
        graph.setdefault(a, set()).add(b)
        graph.setdefault(b, set())
    active, finished, stack = set(), set(), []

    def visit(v):
        if v in active:
            return stack[stack.index(v):] + [v]
        if v in finished:
            return None
        active.add(v)
        stack.append(v)
        for w in sorted(graph[v]):
            found = visit(w)
            if found:
                return found
        stack.pop()
        active.remove(v)
        finished.add(v)
        return None

    for v in sorted(graph):
        found = visit(v)
        if found:
            return found
    return None


class Model:
    def __init__(self, case, mechanism="IOP", multi="MGET-1", retries=2,
                 cut_policy="publish", control="NONE", fifo="park", r6="connection", r6_track=False,
                 gate_rule="G", raw_reads="slot"):
        self.case, self.ops = case, case.commands
        if raw_reads not in RAW_READS:
            raise ValueError("unknown raw-read rule " + raw_reads)
        self.raw_reads = raw_reads
        self.mechanism, self.multi, self.retries = mechanism, multi, retries
        self.cut_policy, self.control, self.fifo = cut_policy, control, fifo
        if gate_rule not in GATE_RULES:
            raise ValueError("unknown gate rule " + gate_rule)
        self.gate_rule = gate_rule
        if r6 not in R6_RULES:
            raise ValueError("unknown R6 rule " + r6)
        self.r6 = r6
        # R6 belongs to the strict gate: only the IOP executable defers writes at owners.
        self.r6_any = r6 in ("any", "any-reads") and mechanism == "IOP"
        self.r6_reads_only = r6 == "any-reads"
        # Diagnostic for the connection rule: record the foreign deferred writes each task finds
        # when it reaches its owner WITHOUT waiting for them, and label every first owner step
        # (sample, prepare) taken while one is still unapplied: an overtake the any rule forbids.
        self.r6_track = bool(r6_track) and r6 == "connection" and mechanism == "IOP"
        self.n = len(self.ops)
        self.all = (1 << self.n) - 1
        self.names = {c.name: i for i, c in enumerate(self.ops)}
        if len(self.names) != self.n:
            raise ValueError("command names must be unique")
        self.keys = tuple(sorted({k for c in self.ops for k in c.keys}))
        self.ki = {k: i for i, k in enumerate(self.keys)}
        self.versioned = {self.ki[k] for k in case.versioned}
        owners = dict(case.owners) or {k: i for i, k in enumerate(self.keys)}
        self.owners = owners
        self.owner_ids = tuple(sorted(set(owners.values())))
        if set(owners) != set(self.keys):
            raise ValueError("owners must map every key")
        producers = dict(case.producers)
        self.pipes = sorted({c.pipe for c in self.ops})
        self.by_pipe = {p: [i for i, c in enumerate(self.ops) if c.pipe == p] for p in self.pipes}
        self.prev, self.prev_write, self.waits, self.base_ext = [], [], [], []
        self.write_mask = sum(1 << i for i, c in enumerate(self.ops) if c.writes)
        for i, c in enumerate(self.ops):
            if c.kind not in ("GET", "MGET", "SET", "MSET", "INCR"):
                raise ValueError("unsupported command " + c.kind)
            if not c.keys or len(set(c.keys)) != len(c.keys):
                raise ValueError("keys must be nonempty and unique")
            if c.path not in ("owner", "local", "raw", "rawcert") or (c.path != "owner" and c.kind != "GET"):
                raise ValueError("read-local and raw-slot reads are single-key GET paths")
            if c.kind in ("GET", "SET", "INCR") and len(c.keys) != 1:
                raise ValueError("single-key command has multiple keys")
            if c.kind in ("SET", "MSET") and len(c.values) != len(c.keys):
                raise ValueError("write values must match keys")
            older = [j for j in self.by_pipe[c.pipe] if j < i]
            self.prev.append(older[-1] if older else -1)
            writes = [j for j in older if self.ops[j].writes]
            self.prev_write.append(writes[-1] if writes else -1)
            waits = {self.names[w] for j in older + [i] for w in self.ops[j].wait}
            if i in waits:
                raise ValueError("a command cannot wait for its own reply")
            # A received reply implies reception of its ROB prefix. This ext
            # dependency persists on all subsequently sent commands.
            ext = {j for w in waits for j in self.by_pipe[self.ops[w].pipe] if j <= w}
            self.waits.append(sum(1 << w for w in waits))
            self.base_ext.append(sum(1 << w for w in ext))
        self.tasks, self.op_tasks, lane_names = [], [[] for _ in self.ops], []
        for i, c in enumerate(self.ops):
            for j, k in enumerate(c.keys):
                lane = (producers.get(c.pipe, c.pipe), owners[k])
                if lane not in lane_names:
                    lane_names.append(lane)
                t = len(self.tasks)
                self.tasks.append((i, j, self.ki[k], lane_names.index(lane)))
                self.op_tasks[i].append(t)
        self.lane_names = lane_names
        self.task_masks = [sum(1 << t for t in ts) for ts in self.op_tasks]
        self.key_masks = [sum(1 << self.ki[k] for k in c.keys) for c in self.ops]
        self.older_same_key = []
        for i, j, k, lane in self.tasks:
            self.older_same_key.append(sum(1 << p for p in self.by_pipe[self.ops[i].pipe]
                if p < i and self.key_masks[p] & (1 << k)))
        self.local = [c.path == "local" and self.ki[c.keys[0]] not in self.versioned for c in self.ops]
        # Normal MSET atomically installs records on every member, including
        # initially in-place keys. The optional ideal in-place unit is a control.
        if case.inplace_groups and self.versioned:
            raise ValueError("the ideal in-place group control requires in-place keys")
        self.initial = State(0, 0, 0, 0, 0, (-1,) * self.n, 0,
            tuple((-(k + 1),) for k in range(len(self.keys))),
            tuple((NONE,) * len(c.keys) if c.reads else () for c in self.ops),
            tuple((NONE,) * len(c.keys) if c.reads else () for c in self.ops),
            0, (0,) * self.n, (0,) * self.n, (-1,) * self.n,
            tuple(() for _ in lane_names), (0,) * self.n, 0,
            (0,) * (len(self.owner_ids) * self.n), (0,) * len(self.tasks))

    def owner_step(self, s, i, keys):
        activity = s.activity
        if self.multi == "STRICT-READ":
            for owner in {self.owners[key] for key in keys}:
                slot = self.owner_ids.index(owner) * self.n + i
                activity = put(activity, slot, activity[slot] + 1)
        return activity

    def other_activity(self, s, i, key):
        start = self.owner_ids.index(self.owners[key]) * self.n
        # A collect's own resumptions advance its expected serial. Every other
        # owner invocation invalidates it, including reads and preparation.
        return tuple(s.activity[start + j] for j in range(self.n) if j != i)

    def label(self, i):
        return self.ops[i].name if i >= 0 else "init:" + self.keys[-i - 1]

    def performed(self, s, i):
        return bool(s.done & (1 << i)) and s.epochs[i] <= s.m

    def completed(self, s):
        """Least fixed point of the DECIDED rule; a cycle stays incomplete."""
        if self.mechanism != "PWT_DECIDED":
            return sum(1 << i for i, c in enumerate(self.ops) if c.writes and self.performed(s, i))
        complete = 0
        changed = True
        while changed:
            changed = False
            for i, c in enumerate(self.ops):
                if not c.writes or complete & (1 << i) or not self.performed(s, i):
                    continue
                dependencies = 0
                p = self.prev_write[i]
                if p >= 0:
                    dependencies |= 1 << p
                for key in c.keys:
                    order = s.co[self.ki[key]]
                    prev = order[order.index(i) - 1]
                    if prev >= 0:
                        dependencies |= 1 << prev
                if dependencies & ~complete == 0:
                    complete |= 1 << i
                    changed = True
        return complete

    def vgroup(self, i):
        """A versioned group write: every effect is a version whose ticket is drawn at its decision
        (apply/Done here), never an in-place value. The model's MSET (the version-record path)."""
        return self.ops[i].kind == "MSET" and not self.case.inplace_groups

    def gate(self, s, i):
        if self.mechanism != "IOP" or self.control == "NO_GATE":
            return True
        p = self.prev_write[i]
        if p < 0:
            return True
        if self.control == "APPLIED_ONLY":
            return bool(s.done & (1 << p))
        if self.gate_rule != "G" and self.vgroup(p):
            if self.vgroup(i):
                if self.gate_rule == "GPRIME_NC_EARLY":
                    return True  # negative-control: W2 may decide (draw) before W1 is applied
                return bool(s.done & (1 << p))  # G': W1 applied (decided)
            if self.gate_rule == "GPRIME_NC_INPLACE":
                return bool(s.done & (1 << p))  # negative-control: G' for a non-group successor
        return self.performed(s, p)

    def has_records(self, s, k):
        return k in self.versioned or (not self.case.inplace_groups and
            any(w >= 0 and self.ops[w].kind == "MSET" for w in s.co[k]))

    def predecessors_pending(self, s, t):
        _, _, k, _ = self.tasks[t]
        pending = self.older_same_key[t] & ~s.done
        for p in range(self.n):
            if not pending & (1 << p):
                continue
            # BUNDLE fragments finish separately. Validated reads retain every
            # same-key position until the whole candidate is accepted: retrying
            # after a younger own write would otherwise violate A1.
            if self.multi == "BUNDLE" and not self.ops[p].writes:
                j = self.ops[p].keys.index(self.keys[k])
                if s.rf[p][j] != NONE:
                    continue
            return True
        return False

    def r6_waits(self, s, t):
        """R6 any: t still queues behind a foreign deferred write that is not yet applied."""
        return self.r6_any and bool(s.blockers[t] & ~s.done)

    def r6_overtakes(self, s, t):
        """Tracked connection rule: labels a first owner step of t that passes a foreign write
        which reached the owner before t, was deferred then, and is still unapplied."""
        pending = s.blockers[t] & ~s.done if self.r6_track else 0
        if not pending:
            return ""
        return " [R6 overtakes deferred " + ",".join(
            self.ops[w].name for w in range(self.n) if pending & (1 << w)) + "]"

    def r6_deferred(self, s, t):
        """t is a write fragment the strict gate holds at its owner right now: dequeued, not
        prepared (the gate witness) and its op unapplied, and it cannot pass: G fails, an older
        same-key task of its connection is pending, or (any) it queues behind a foreign write."""
        i = self.tasks[t][0]
        if not self.ops[i].writes or not s.ready & (1 << t) or s.prepared & (1 << t) or s.done & (1 << i):
            return False
        return not self.gate(s, i) or self.predecessors_pending(s, t) or self.r6_waits(s, t)

    def r6_blockers(self, s, t):
        """Foreign writes on t's key held at t's owner when t reaches it (R6 any; recorded
        without effect when tracking). Same-connection waits are predecessors_pending alone."""
        if not (self.r6_any or self.r6_track):
            return 0
        i, _, k, _ = self.tasks[t]
        if self.r6_any and self.r6_reads_only and self.ops[i].writes:
            return 0
        pipe = self.ops[i].pipe
        found = 0
        for other, (oi, _, ok, _) in enumerate(self.tasks):
            # One key has one owner, so same key = same owner.
            if ok == k and self.ops[oi].pipe != pipe and self.r6_deferred(s, other):
                found |= 1 << oi
        return found

    def local_active(self, s, i):
        return self.local[i] and not s.fallback & (1 << i)

    def source(self, s, i, k, cut, newest=False):
        for w in reversed(s.co[k]):
            if w < 0 or newest or s.epochs[w] <= cut:
                return w
            # Same-connection forwarding, including above-M committed records.
            if self.ops[w].pipe == self.ops[i].pipe and w < i:
                return w
        raise AssertionError("missing initial value")

    def value(self, co, rf, source, k):
        if source < 0:
            return 0
        c = self.ops[source]
        j = c.keys.index(self.keys[k])
        if c.kind == "INCR":
            return 1 + self.value(co, rf, rf[source][j], k)
        return c.values[j]

    def can_sample(self, s, i, k, complete):
        if self.mechanism != "PWT_DECIDED":
            return True
        latest = s.co[k][-1]
        return latest < 0 or bool(complete & (1 << latest))

    def transitions(self, s):
        complete = self.completed(s)
        # Client send/publication; each producer/owner lane is an actual FIFO.
        for i, c in enumerate(self.ops):
            bit = 1 << i
            if s.sent & bit:
                continue
            p = self.prev[i]
            if p >= 0 and not s.sent & (1 << p):
                continue
            if self.waits[i] & ~s.replied:
                continue
            if self.multi == "STRICT-READ":
                older = [j for j in self.by_pipe[c.pipe] if j < i]
                # Production retains the complete connection position around
                # a synthetic one-child EXEC, including retry and retirement.
                if any((c.kind == "MGET" or self.ops[j].kind == "MGET") and
                       not s.replied & (1 << j) for j in older):
                    continue
            lanes, ready = s.lanes, s.ready
            for t in self.op_tasks[i]:
                if self.local[i]:
                    ready |= 1 << t
                else:
                    lane = self.tasks[t][3]
                    lanes = put(lanes, lane, lanes[lane] + (t,))
            ext = self.base_ext[i] | sum(1 << p for p in self.by_pipe[c.pipe] if s.replied & (1 << p))
            fallback = " (records: owner fallback)" if c.path == "local" and not self.local[i] else ""
            yield (f"publish {c.name}, cut={s.m}{fallback}", s._replace(sent=s.sent | bit,
                ready=ready, lanes=lanes, cuts=put(s.cuts, i, s.m), ext=put(s.ext, i, ext)))
        # A lane visit removes its head into an owner-local resumable task list.
        # In park mode, any of these tasks may be deferred while another runs.
        for lane, queue in enumerate(s.lanes):
            if not queue:
                continue
            t = queue[0]
            i, j, k, _ = self.tasks[t]
            if self.fifo == "strict":
                if any(s.ready & (1 << old) and not s.done & (1 << self.tasks[old][0])
                       and self.tasks[old][3] == lane for old in range(len(self.tasks))):
                    continue
            behind = self.r6_blockers(s, t)
            names = ",".join(self.ops[w].name for w in range(self.n) if behind & (1 << w))
            yield (f"owner {self.lane_names[lane][1]} visits lane {self.lane_names[lane][0]}, "
                   f"dequeue/park {self.ops[i].name}:{self.keys[k]}" +
                   (f", R6 {'behind' if self.r6_any else 'finds'} deferred {names}" if behind else ""),
                   s._replace(lanes=put(s.lanes, lane, queue[1:]), ready=s.ready | (1 << t),
                              blockers=put(s.blockers, t, behind) if behind else s.blockers))
        # Read fragments and write preparations. Validated reads keep their
        # FIFO positions until acceptance; BUNDLE releases each sampled key.
        for t, (i, j, k, lane) in enumerate(self.tasks):
            bit = 1 << i
            if not s.ready & (1 << t) or s.done & bit:
                continue
            if self.predecessors_pending(s, t) or self.r6_waits(s, t):
                continue
            c = self.ops[i]
            if c.writes:
                if s.prepared & (1 << t) or not self.gate(s, i):
                    continue
                # Preparation installs nothing. Claims and multi-owner decision
                # are abstracted into one atomic step after every fragment is ready.
                yield (f"prepare {c.name}:{self.keys[k]} (gate passed)" + self.r6_overtakes(s, t),
                       s._replace(prepared=s.prepared | (1 << t),
                                  activity=self.owner_step(s, i, (self.keys[k],))))
                continue
            if self.local_active(s, i) and self.has_records(s, k):
                lanes = put(s.lanes, lane, s.lanes[lane] + (t,))
                yield (f"read-local refuses records {c.name}:{self.keys[k]}; queue owner fallback",
                    s._replace(ready=s.ready & ~(1 << t), lanes=lanes, fallback=s.fallback | bit))
                continue
            if self.local_active(s, i) and any(p < i and self.local_active(s, p) and not s.done & (1 << p)
                                     for p in self.by_pipe[c.pipe]):
                continue
            if s.phase[i] != 0 or s.rf[i][j] != NONE or not self.can_sample(s, i, k, complete):
                continue
            # Holds delay sampling; they do not independently advance one
            # fragment of a common snapshot. A whole-command retry refreshes it.
            cut = s.m if self.cut_policy == "sample" else s.cuts[i]
            # STRICT7GATE: path "raw" is an owner read of the physical table slot (SCAN, MEMORY
            # USAGE): it returns the newest applied version, whatever its ticket and M. Path
            # "rawcert" reads the same slot and certifies its reply with the tickets drawn so far
            # (X = the drawn sequence at the read; the reply waits for M >= X).
            # STRICTFIX8: under --raw-reads cut a raw read resolves at its cut like an owner read.
            src = self.source(s, i, k, cut, newest=c.path == "rawcert" or
                              (c.path == "raw" and self.raw_reads == "slot"))
            epochs = (put(s.epochs, i, max(0, max(s.epochs, default=0))) if c.path == "rawcert"
                      else s.epochs)
            rf_i = put(s.rf[i], j, src)
            marker = s.co[k][-1] if self.multi == "SLOT-MARKER" else src
            if self.multi == "STRICT-READ":
                # M is a conservative certificate: even an unrelated prefix
                # advance retries. co images detect in-place overwrite / ABA.
                owner = self.owners[self.keys[k]]
                marker = (src, s.m, tuple(s.co[q] for q, key in enumerate(self.keys)
                                         if self.owners[key] == owner),
                          self.other_activity(s, i, self.keys[k]))
            markers = put(s.markers, i, put(s.markers[i], j, marker))
            all_sampled = NONE not in rf_i
            validate = len(c.keys) > 1 and self.multi != "BUNDLE"
            done = s.done | bit if all_sampled and not validate else s.done
            phase = put(s.phase, i, 1) if all_sampled and validate else s.phase
            yield (f"{'local' if self.local_active(s, i) else 'owner'} sample {c.name}:{self.keys[k]} "
                   f"<- {self.label(src)}, cut={cut}, marker={marker if self.multi == 'STRICT-READ' else self.label(marker)}"
                   + self.r6_overtakes(s, t),
                   s._replace(rf=put(s.rf, i, rf_i), markers=markers, done=done, phase=phase,
                              epochs=epochs,
                              activity=s.activity if self.local_active(s, i) else
                              self.owner_step(s, i, (self.keys[k],))))
        for i, c in enumerate(self.ops):
            bit = 1 << i
            if not s.sent & bit or s.done & bit:
                continue
            if c.writes:
                if s.prepared & self.task_masks[i] != self.task_masks[i]:
                    continue
                # A prepared group cannot pass a still-pending same-key command.
                if any(self.predecessors_pending(s, t) or self.r6_waits(s, t) for t in self.op_tasks[i]):
                    continue
                epochs = s.epochs
                versioned = (c.kind == "MSET" and not self.case.inplace_groups) or self.has_records(s, self.ki[c.keys[0]])
                x = max(1, max(epochs, default=0) + 1) if versioned else 0
                rf = s.rf
                if c.kind == "INCR":
                    src = s.co[self.ki[c.keys[0]]][-1]
                    rf = put(rf, i, (src,))
                co = s.co
                for key in c.keys:
                    k = self.ki[key]
                    co = put(co, k, co[k] + (i,))
                yield (f"apply/Done {c.name}, X={x}" +
                    (f", RMW reads {self.label(rf[i][0])}" if c.kind == "INCR" else ""),
                    s._replace(co=co, rf=rf, done=s.done | bit, epochs=put(epochs, i, x),
                               activity=self.owner_step(s, i, c.keys)))
            elif s.phase[i] == 1:
                for j, kname in enumerate(c.keys):
                    t = self.op_tasks[i][j]
                    if s.validated & (1 << t):
                        continue
                    k = self.ki[kname]
                    if not self.can_sample(s, i, k, complete):
                        continue
                    if self.multi == "SLOT-MARKER":
                        now = s.co[k][-1]
                    else:
                        cut = s.cuts[i] if self.multi == "FIXED-CUT" else s.m
                        now = self.source(s, i, k, cut)
                    visible = now
                    if self.multi == "STRICT-READ":
                        owner = self.owners[kname]
                        now = (now, s.m, tuple(s.co[q] for q, key in enumerate(self.keys)
                                              if self.owners[key] == owner),
                               self.other_activity(s, i, kname))
                    if now == s.markers[i][j]:
                        validated = s.validated | (1 << t)
                        done = s.done | bit if validated & self.task_masks[i] == self.task_masks[i] else s.done
                        yield (f"validate {c.name}:{kname} = {self.label(visible)}",
                               s._replace(validated=validated, done=done,
                                          activity=self.owner_step(s, i, (kname,))))
                    else:
                        attempts = s.attempts[i] + 1
                        phase = 2 if attempts >= self.retries else 0
                        yield (f"validate {c.name}:{kname} changed to {self.label(visible)}; "
                            + ("claim fallback" if phase == 2 else "retry with fresh cut"),
                            s._replace(attempts=put(s.attempts, i, attempts),
                                phase=put(s.phase, i, phase),
                                rf=put(s.rf, i, (NONE,) * len(c.keys)),
                                markers=put(s.markers, i, (NONE,) * len(c.keys)),
                                cuts=put(s.cuts, i, s.m), validated=s.validated & ~self.task_masks[i],
                                activity=self.owner_step(s, i, (kname,))))
            elif s.phase[i] == 2:
                if all(self.can_sample(s, i, self.ki[k], complete) for k in c.keys):
                    rf_i = tuple(self.source(s, i, self.ki[k], s.m) for k in c.keys)
                    yield (f"claim read {c.name} atomically at M={s.m}",
                           s._replace(rf=put(s.rf, i, rf_i), done=s.done | bit,
                                      activity=self.owner_step(s, i, c.keys)))
        # Prefix publication is independent of decision/application. One step per
        # epoch permits arbitrary finite lag and every possible interleaving.
        if s.m < max(s.epochs, default=0):
            yield (f"advance prefix M {s.m}->{s.m + 1}", s._replace(m=s.m + 1))
        # ROB order applies to delivery, independently of physical application.
        for p, ids in self.by_pipe.items():
            i = next((i for i in ids if not s.replied & (1 << i)), None)
            if i is None or not s.done & (1 << i):
                continue
            c = self.ops[i]
            if c.writes:
                if self.mechanism != "DEFAULT" and self.control != "NO_ACK_M" and not self.performed(s, i):
                    continue
                # Blind ACK-P0 is intentionally reproduced in PWT_DECIDED.
                if self.mechanism == "PWT_DECIDED" and c.kind == "INCR" and not complete & (1 << i):
                    continue
            elif c.path == "rawcert" and s.epochs[i] > s.m:
                continue  # STRICT7GATE: the certified raw read retires under rule R
            yield (f"reply {c.name}", s._replace(replied=s.replied | (1 << i)))

    def finished(self, s):
        return s.replied == self.all and (self.mechanism != "PWT_DECIDED" or
            self.completed(s) & self.write_mask == self.write_mask)

    def target(self, s):
        if self.case.verdict == "CHECK":
            return False
        for name, key, value in self.case.reads:
            i, k = self.names[name], self.ki[key]
            if not s.done & (1 << i):
                return False
            src = s.rf[i][self.ops[i].keys.index(key)]
            if src == NONE or self.value(s.co, s.rf, src, k) != value:
                return False
        if self.case.final and s.done & self.write_mask != self.write_mask:
            return False
        for key, value in self.case.final:
            k = self.ki[key]
            if self.value(s.co, s.rf, s.co[k][-1], k) != value:
                return False
        for key, first, second in self.case.coherence:
            order = s.co[self.ki[key]]
            if self.names[first] not in order or self.names[second] not in order:
                return False
            if order.index(self.names[first]) >= order.index(self.names[second]):
                return False
        return True

    def axioms(self, s):
        """Pure graph checker: no gate, watermark, hold, or scheduler predicates."""
        po, rf, co, fr = set(), set(), set(), set()
        per_key = []
        a2 = []
        present = s.done
        for k, key in enumerate(self.keys):
            events = [i for i, c in enumerate(self.ops) if present & (1 << i) and key in c.keys]
            poloc = {(a, b) for a in events for b in events if a < b and self.ops[a].pipe == self.ops[b].pipe}
            order = s.co[k]
            co_k = {(a, b) for ai, a in enumerate(order) for b in order[ai + 1:]}
            rf_k, fr_k = set(), set()
            for i in events:
                c = self.ops[i]
                if not c.reads:
                    continue
                src = s.rf[i][c.keys.index(key)]
                if src == NONE:
                    continue
                rf_k.add((src, i))
                for later in order[order.index(src) + 1:]:
                    if later != i:  # RMW's read/write halves belong to ONE event.
                        fr_k.add((i, later))
                if c.writes and order.index(i) != order.index(src) + 1:
                    a2.append(f"RMW {c.name}:{key} is not co-adjacent to {self.label(src)}")
                if src >= 0:
                    for other in c.keys:
                        if other not in self.ops[src].keys:
                            continue
                        j = c.keys.index(other)
                        actual = s.rf[i][j]
                        if actual == NONE:
                            continue
                        other_order = s.co[self.ki[other]]
                        if other_order.index(actual) < other_order.index(src):
                            a2.append(f"{c.name} observes {self.label(src)}:{key} but older {self.label(actual)}:{other}")
            per_key.append((key, poloc | rf_k | co_k | fr_k))
            po |= poloc
            rf |= rf_k
            co |= co_k
            fr |= fr_k
        # Full po is reported separately; only po-loc participates in A1.
        po = {(a, b) for a in range(self.n) for b in range(a + 1, self.n)
              if present & (1 << a) and present & (1 << b) and self.ops[a].pipe == self.ops[b].pipe}
        ppo = {(a, b) for a, b in po if self.ops[a].writes and self.ops[b].writes}
        ext = {(a, b) for b in range(self.n) if present & (1 << b)
               for a in range(self.n) if s.ext[b] & (1 << a) and present & (1 << a)}
        def external(edges):
            return {(a, b) for a, b in edges if a < 0 or b < 0 or self.ops[a].pipe != self.ops[b].pipe}
        ghb = ppo | ext | external(rf) | external(co) | external(fr)
        failures = {}
        cycles = [(key, cycle(edges)) for key, edges in per_key]
        cycles = [(key, cyc) for key, cyc in cycles if cyc]
        if cycles:
            failures["A1"] = {key: [self.label(i) for i in cyc] for key, cyc in cycles}
        if a2:
            failures["A2"] = sorted(set(a2))
        cyc = cycle(ghb)
        if cyc:
            failures["A3"] = [self.label(i) for i in cyc]
        # A4: a multi-key read is ONE event, including its internal reads-from
        # and from-read edges. A1 checks each key separately; A3's external-only
        # edges alone omit the MGET->own-younger-write edge of the instant gap.
        multi_reads = {i for i, c in enumerate(self.ops) if c.kind == "MGET"}
        instant = {(a, b) for a, b in rf | fr if a in multi_reads or b in multi_reads}
        cyc = cycle(ghb | instant)
        if cyc and not failures.get("A3"):
            failures["A4"] = [self.label(i) for i in cyc]
        relations = {"po": po, "ppo": ppo, "rf": rf, "co": co, "fr": fr, "ext": ext,
                     "rfe": external(rf), "coe": external(co), "fre": external(fr)}
        return failures, relations

    def outcome(self, s):
        reads, reads_from = {}, {}
        for i, c in enumerate(self.ops):
            if c.reads and s.done & (1 << i):
                reads[c.name] = {k: self.value(s.co, s.rf, s.rf[i][j], self.ki[k])
                                 for j, k in enumerate(c.keys)}
                reads_from[c.name] = {k: self.label(s.rf[i][j]) for j, k in enumerate(c.keys)}
        return {"reads": reads, "reads_from": reads_from,
                "final": {k: self.value(s.co, s.rf, s.co[ki][-1], ki) for ki, k in enumerate(self.keys)},
                "co": {k: [self.label(w) for w in s.co[ki]] for ki, k in enumerate(self.keys)},
                "unfinished_replies": [c.name for i, c in enumerate(self.ops) if not s.replied & (1 << i)],
                "incomplete_writes": [c.name for i, c in enumerate(self.ops)
                    if c.writes and not self.completed(s) & (1 << i)]}

    def witness(self, s, trace):
        failures, relations = self.axioms(s)
        return {"outcome": self.outcome(s), "axioms": failures, "trace": list(trace),
                "relations": {name: [[self.label(a), self.label(b)] for a, b in sorted(edges)]
                              for name, edges in relations.items()}}

    def signature(self, s):
        return s.co, s.rf

    def oracle(self, limit=1000000):
        """Enumerate candidate co/rf independently of all operational transitions.

        Tests A1/A2/A3 against the minimum ext implied by the client program.
        RMW values are computed from their rf; adjacency is checked by A2.
        """
        write_orders = []
        for k, key in enumerate(self.keys):
            writers = [i for i, c in enumerate(self.ops) if c.writes and key in c.keys]
            write_orders.append(tuple((-(k + 1),) + order for order in itertools.permutations(writers)))
        slots = [(i, j, self.ki[k]) for i, c in enumerate(self.ops) if c.reads for j, k in enumerate(c.keys)]
        candidates, allowed, target_allowed, target_forbidden = 0, set(), 0, 0
        examples = {}
        for co in itertools.product(*write_orders):
            sources = [tuple(w for w in co[k] if w != i) for i, j, k in slots]
            for choices in itertools.product(*sources):
                candidates += 1
                if candidates > limit:
                    return {"complete": False, "candidates": candidates - 1}, allowed
                rf = self.initial.rf
                for (i, j, k), w in zip(slots, choices):
                    rf = put(rf, i, put(rf[i], j, w))
                s = self.initial._replace(done=self.all, sent=self.all, replied=self.all,
                    epochs=tuple(0 if c.writes else -1 for c in self.ops), co=co, rf=rf,
                    ext=tuple(self.base_ext))
                failures, _ = self.axioms(s)
                if not failures:
                    allowed.add(self.signature(s))
                # Only interpret values of valid RMW dependencies. Invalid RMW
                # rf can form recursive value definitions and is already rejected.
                if not any("RMW" in reason for reason in failures.get("A2", [])):
                    if self.target(s):
                        if failures:
                            target_forbidden += 1
                        else:
                            target_allowed += 1
                for ax in failures:
                    examples.setdefault(ax, failures[ax])
        return {"complete": True, "candidates": candidates, "allowed_executions": len(allowed),
                "target_allowed": target_allowed, "target_forbidden": target_forbidden,
                "rejection_examples": examples}, allowed


def explore(model, state_limit=2000000, oracle_limit=1000000):
    start = time.monotonic()
    seen, trace = set(), []
    terminal_signatures, bad, deadlocks = set(), {}, {}
    terminal_states = deadlock_states = transitions = target_states = 0
    client_deadlock_states = completion_deadlock_states = 0
    prefix_checks, prefix_violations = 0, {"A1": 0, "A2": 0, "A3": 0, "A4": 0}
    graph_cache = {}
    target_witness = fallback_witness = None
    violations = {"A1": 0, "A2": 0, "A3": 0, "A4": 0}
    incomplete = False
    max_depth = 0
    overtakes, overtake_kinds, overtake_examples = 0, {}, {}

    def dfs(s):
        nonlocal transitions, terminal_states, deadlock_states, target_states
        nonlocal client_deadlock_states, completion_deadlock_states
        nonlocal target_witness, fallback_witness, incomplete, max_depth, prefix_checks, overtakes
        if s in seen or incomplete:
            return
        if len(seen) >= state_limit:
            incomplete = True
            return
        seen.add(s)
        max_depth = max(max_depth, len(trace))
        # Check every accepted execution prefix. Candidate collect/retry reads
        # are not events until accepted. Many scheduler states share one graph.
        graph_key = (s.done, s.co,
            tuple(s.rf[i] if s.done & (1 << i) else () for i in range(model.n)),
            tuple(s.ext[i] if s.done & (1 << i) else 0 for i in range(model.n)))
        if graph_key not in graph_cache:
            graph_cache[graph_key] = model.axioms(s)[0]
        prefix_checks += 1
        for ax in graph_cache[graph_key]:
            prefix_violations[ax] += 1
        moves = list(model.transitions(s))
        terminal = model.finished(s)
        if terminal or not moves:
            if terminal:
                terminal_states += 1
                terminal_signatures.add(model.signature(s))
            else:
                deadlock_states += 1
                if s.replied == model.all:
                    completion_deadlock_states += 1
                else:
                    client_deadlock_states += 1
                outcome_key = json.dumps(model.outcome(s), sort_keys=True)
                if outcome_key not in deadlocks:
                    deadlocks[outcome_key] = model.witness(s, trace)
            failures, _ = model.axioms(s)
            for ax in failures:
                violations[ax] += 1
            if failures:
                # Every distinct bad observable/co outcome has a concrete trace.
                key = json.dumps({"outcome": model.outcome(s), "axioms": sorted(failures)}, sort_keys=True)
                if key not in bad:
                    bad[key] = model.witness(s, trace)
            if model.target(s):
                target_states += 1
                if target_witness is None:
                    target_witness = model.witness(s, trace)
            if terminal and fallback_witness is None and any("claim read" in action for action in trace):
                fallback_witness = model.witness(s, trace)
            # No user-visible behavior after all replies/completions. M may lag
            # in DEFAULT; advancing it cannot change this complete execution.
            if terminal:
                return
        for action, nxt in moves:
            transitions += 1
            trace.append(action)
            if model.r6_track and "[R6 overtakes" in action:
                overtakes += 1
                name = action.split(":", 1)[0].split()[-1]
                kind = model.ops[model.names[name]].kind
                overtake_kinds[kind] = overtake_kinds.get(kind, 0) + 1
                overtake_examples.setdefault(kind, list(trace))
            dfs(nxt)
            trace.pop()
            if incomplete:
                break

    dfs(model.initial)
    operational_seconds = time.monotonic() - start
    # Drop the state graph before the oracle, keeping all outcome signatures.
    states = len(seen)
    graph_count = len(graph_cache)
    del seen, graph_cache
    oracle_start = time.monotonic()
    oracle, allowed = model.oracle(oracle_limit)
    missing = allowed - terminal_signatures
    extra = terminal_signatures - allowed
    missing_examples, missing_executions = [], []
    for co, rf in sorted(missing):
        s = model.initial._replace(done=model.all, sent=model.all, replied=model.all,
            epochs=tuple(0 if c.writes else -1 for c in model.ops), co=co, rf=rf,
            ext=tuple(model.base_ext))
        missing_examples.append(model.outcome(s))
        missing_executions.append(model.witness(s, ()))
    result = {"case": model.case.name, "mechanism": model.mechanism, "multi": model.multi,
        "control": model.control, "cut_policy": model.cut_policy, "fifo": model.fifo, "r6": model.r6,
        "gate_rule": model.gate_rule,
        "raw_reads": model.raw_reads,
        "retry_failures_before_claim": model.retries, "expected": model.case.verdict,
        "program": dataclasses.asdict(model.case), "complete": not incomplete,
        "states": states, "transitions": transitions, "max_depth": max_depth,
        "prefix_checks": prefix_checks, "distinct_prefix_graphs": graph_count,
        "axiom_violating_prefix_states": prefix_violations,
        "terminal_states": terminal_states, "terminal_executions": len(terminal_signatures),
        "target_states": target_states, "target_reachable": bool(target_states),
        "target_status": "REACHABLE" if target_states else ("UNKNOWN" if incomplete else "UNREACHABLE"),
        "deadlock_states": deadlock_states, "deadlock_outcomes": len(deadlocks),
        "client_deadlock_states": client_deadlock_states, "completion_deadlock_states": completion_deadlock_states,
        "axiom_violating_states": violations, "bad_outcomes": len(bad),
        "target_witness": target_witness, "violations": list(bad.values()),
        "deadlocks": list(deadlocks.values()), "fallback_witness": fallback_witness,
        "oracle": oracle, "axiom_allowed_but_not_operational": len(missing),
        "missing_outcomes": missing_examples, "missing_executions": missing_executions,
        "operational_but_axiom_rejected": len(extra),
        "r6_track": model.r6_track, "r6_overtaking_transitions": overtakes,
        "r6_overtake_kinds": overtake_kinds, "r6_overtake_examples": overtake_examples,
        "seconds": round(operational_seconds, 6),
        "oracle_seconds": round(time.monotonic() - oracle_start, 6)}
    if incomplete or not oracle.get("complete"):
        result["verdict"] = "INCOMPLETE"
    elif (model.mechanism == "IOP" and model.multi in ("MGET-1", "STRICT-READ") and model.control == "NONE"
          and model.gate_rule in ("G", "GPRIME")):
        result["verdict"] = "PASS" if (not bad and not deadlocks and
            (model.case.verdict == "CHECK" or result["target_reachable"] == (model.case.verdict == "ALLOW"))
            and not missing) else "FINDING"
    else:
        result["verdict"] = "EXPLORED"
    # Replay every emitted operational witness through the transition relation.
    # This also catches accidental loss of path-specific ext or cut information
    # when merging scheduler states. Oracle-only examples have no schedule.
    witnesses = list(bad.values()) + list(deadlocks.values())
    witnesses += [w for w in (target_witness, fallback_witness) if w is not None]
    replayed = set()
    for w in witnesses:
        steps = tuple(w["trace"])
        if steps in replayed:
            continue
        replayed.add(steps)
        state = model.initial
        for action in steps:
            successors = [nxt for label, nxt in model.transitions(state) if label == action]
            assert len(successors) == 1, ("non-replayable action", action, len(successors))
            state = successors[0]
        assert model.witness(state, steps) == w, "witness diverges on replay"
    result["replayed_witnesses"] = len(replayed)
    if not incomplete:
        assert bool(bad) == any(prefix_violations.values()), "a bad prefix did not persist to a leaf"
    return result


def shortest(model, state_limit=2000000):
    """Breadth-first search for a SHORTEST schedule to a deadlock and to an axiom-violating
    leaf. explore() reports the first trace its depth-first walk met, which need not be minimal."""
    initial = model.initial
    parent = {initial: None}
    frontier, found, depth = [initial], {}, 0
    while frontier and len(found) < 2:
        following = []
        for s in frontier:
            moves = list(model.transitions(s))
            terminal = model.finished(s)
            if terminal or not moves:
                kinds = ([] if terminal else ["deadlock"]) + (["violation"] if model.axioms(s)[0] else [])
                for kind in kinds:
                    if kind not in found:
                        steps, cursor = [], s
                        while parent[cursor] is not None:
                            cursor, action = parent[cursor]
                            steps.append(action)
                        found[kind] = {"steps": len(steps), **model.witness(s, steps[::-1])}
                if terminal:
                    continue
            for action, nxt in moves:
                if nxt not in parent:
                    if len(parent) >= state_limit:
                        return {"complete": False, **found}
                    parent[nxt] = (s, action)
                    following.append(nxt)
        frontier, depth = following, depth + 1
    return {"complete": True, **found}


def run_job(job):
    case, mechanism, multi, options = job
    model = Model(case, mechanism, multi, options["retries"], options["cut_policy"],
                  options["control"], options["fifo"], options.get("r6", "connection"),
                  options.get("r6_track", False), options.get("gate_rule", "G"),
                  options.get("raw_reads", "slot"))
    result = explore(model, options["state_limit"], options["oracle_limit"])
    if options.get("shortest") and (result["deadlock_states"] or result["bad_outcomes"]):
        result["shortest"] = shortest(model, options["state_limit"])
        for kind in ("deadlock", "violation"):
            if kind not in result["shortest"]:
                continue
            w = result["shortest"][kind]
            state = model.initial
            for action in w["trace"]:
                successors = [nxt for label, nxt in model.transitions(state) if label == action]
                assert len(successors) == 1, ("non-replayable shortest action", action, len(successors))
                state = successors[0]
            replay = model.witness(state, w["trace"])
            assert all(replay[key] == w[key] for key in replay), "shortest witness diverges on replay"
    return result


def load_case(path):
    data = json.loads(Path(path).read_text())
    data.setdefault("verdict", "CHECK")
    data["commands"] = tuple(Command(**{**c, "keys": tuple(c["keys"]),
        "values": tuple(c.get("values", ())), "wait": tuple(c.get("wait", ()))}) for c in data["commands"])
    for name in ("reads", "final", "coherence", "owners", "producers"):
        data[name] = tuple(tuple(x) for x in data.get(name, ()))
    data["versioned"] = tuple(data.get("versioned", ()))
    return Case(**data)


def self_test():
    # Deliberately malformed executions exercise the checker independently of
    # the simulator. Removing an axiom must make these assertions fail.
    tests = []
    mp = Model(next(c for c in suite() if c.name == "MP"))
    s = mp.initial._replace(done=mp.all, co=((-1, 0), (-2, 1)), rf=((), (), (1,), (-1,)),
        epochs=(0, 0, -1, -1), ext=tuple(mp.base_ext))
    assert "A3" in mp.axioms(s)[0]
    tests.append("A3 rejects MP cycle")
    pipelined = Model(next(c for c in suite() if c.name == "MP-pipelined"))
    assert not pipelined.axioms(s._replace(ext=tuple(pipelined.base_ext)))[0]
    tests.append("A3 permits pipelined reader")
    ryow = Model(next(c for c in suite() if c.name == "same-connection-RYOW"))
    s = ryow.initial._replace(done=ryow.all, co=((-1, 0),), rf=((), (-1,)))
    assert "A1" in ryow.axioms(s)[0]
    tests.append("A1 rejects stale own read")
    group = Model(next(c for c in suite() if c.name == "torn-MSET"))
    s = group.initial._replace(done=group.all, co=((-1, 0), (-2, 0)), rf=((), (0, -2)))
    assert "A2" in group.axioms(s)[0]
    tests.append("A2 rejects torn group")
    rmw = Model(Case("rmw", (C("a", 0, "SET", "x", 1), C("b", 1, "INCR", "x"))))
    s = rmw.initial._replace(done=rmw.all, co=((-1, 0, 1),), rf=((), (-1,)))
    assert "A2" in rmw.axioms(s)[0]
    tests.append("A2 rejects nonadjacent RMW")
    s = s._replace(rf=((), (0,)))
    assert not rmw.axioms(s)[0]
    tests.append("RMW does not create a spurious fr self-cycle")
    gap = Model(next(c for c in suite() if c.name == "MGET-one-instant-gap"))
    s = gap.initial._replace(done=gap.all, co=((-1, 1), (-2, 3)),
        rf=((-1, 3), (), (1,), ()), ext=tuple(gap.base_ext))
    assert set(gap.axioms(s)[0]) == {"A4"}
    tests.append("A4 rejects the MGET instant gap independently of A1-A3")
    return tests


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", action="append", help="exact built-in name; repeatable (default: full suite)")
    parser.add_argument("--generated-2x2", action="store_true", help="enumerate all 3,840 bounded GET/SET programs")
    parser.add_argument("--generated-mget-2x2", action="store_true", help="enumerate all 4,096 programs with one MGET")
    parser.add_argument("--generated-rmw-2x2", action="store_true",
                        help="enumerate the 2x2 GET/SET/INCR/MGET/MSET programs with an INCR or MSET")
    parser.add_argument("--r6-cases", action="store_true", help="the R6 wait-cycle and overtaking programs")
    parser.add_argument("--gprime-cases", action="store_true",
                        help="STRICT7GATE: back-to-back versioned group writes and mixed successors")
    parser.add_argument("--raw-cases", action="store_true",
                        help="STRICT7GATE: raw table-slot readers (SCAN, MEMORY USAGE) vs G and G'")
    parser.add_argument("--generated-gprime-2x2", action="store_true",
                        help="STRICT7GATE: two pipelined writes x two observer commands, all storages")
    parser.add_argument("--gate-rule", choices=GATE_RULES, default="G",
                        help="the IOP gate rule (default G: today's predicate)")
    parser.add_argument("--raw-reads", choices=RAW_READS, default="slot",
                        help="STRICTFIX8: path raw reads the table slot (slot, e8d700379c) or resolves "
                             "at its cut (cut, the strictfix8 engine)")
    parser.add_argument("--shard", default="0/1",
                        help="i/n: run only the cases whose index is i modulo n (default 0/1)")
    parser.add_argument("--program", help="custom Case JSON; supports >=3 pipelines x 3 commands")
    parser.add_argument("--mechanisms", default=",".join(MODES))
    parser.add_argument("--multi", default="BUNDLE,MGET-1")
    parser.add_argument("--retries", type=int, default=2, help="failed validation attempts before claim fallback")
    parser.add_argument("--cut-policy", choices=("publish", "sample"), default="publish")
    parser.add_argument("--control", choices=("NONE", "NO_GATE", "APPLIED_ONLY", "NO_ACK_M"), default="NONE")
    parser.add_argument("--fifo", choices=("park", "strict"), default="park")
    parser.add_argument("--r6", choices=R6_RULES, default="connection",
                        help="who waits behind a gate-deferred write (default: connection, the rule at 504a9967e1)")
    parser.add_argument("--r6-track", action="store_true",
                        help="connection rule only: count and label overtakes of earlier-arrived deferred writes")
    parser.add_argument("--shortest", action="store_true",
                        help="add a breadth-first shortest trace to each deadlock / violation result")
    parser.add_argument("--allowed-cores", default="0-111",
                        help="CPU list the inherited affinity must lie within (default 0-111)")
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--state-limit", type=int, default=2000000)
    parser.add_argument("--oracle-limit", type=int, default=1000000)
    parser.add_argument("--output", help="JSON receipt; created exclusively")
    parser.add_argument("--list", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    try:
        allowed = set()
        for part in args.allowed_cores.split(","):
            low, _, high = part.partition("-")
            allowed |= set(range(int(low), int(high or low) + 1))
    except ValueError:
        parser.error("--allowed-cores takes a CPU list such as 0-111 or 112-127")
    if hasattr(os, "sched_getaffinity") and not os.sched_getaffinity(0) <= allowed:
        parser.error(f"run with taskset inside {args.allowed_cores}; stay within the assigned CPU set")
    if sys.flags.optimize:
        parser.error("run without -O: model invariants and witness replay use assertions")
    if args.retries < 1 or args.jobs < 1 or args.jobs > 8 or args.state_limit < 1:
        parser.error("retries/state-limit must be positive; jobs must be 1..8")
    if args.list:
        for c in suite():
            print(c.name)
        return 0
    tests = self_test()
    if args.self_test:
        print(json.dumps({"self_tests": tests, "result": "PASS"}, indent=2))
        return 0
    if sum(bool(x) for x in (args.program, args.generated_2x2, args.generated_mget_2x2,
                                 args.generated_rmw_2x2, args.r6_cases, args.gprime_cases,
                                 args.generated_gprime_2x2, args.raw_cases)) > 1:
        parser.error("choose one program source")
    try:
        shard_index, shard_count = (int(x) for x in args.shard.split("/"))
        assert 0 <= shard_index < shard_count
    except (ValueError, AssertionError):
        parser.error("--shard takes i/n with 0 <= i < n")
    if args.gprime_cases:
        cases = gprime_cases()
    elif args.raw_cases:
        cases = raw_cases()
    elif args.generated_gprime_2x2:
        cases = list(generated_gprime_2x2())
    elif args.generated_2x2:
        cases = list(generated_2x2())
    elif args.generated_mget_2x2:
        cases = list(generated_mget_2x2())
    elif args.generated_rmw_2x2:
        cases = list(generated_rmw_2x2())
    elif args.r6_cases:
        cases = r6_cases()
    else:
        cases = [load_case(args.program)] if args.program else suite()
    if args.case:
        unknown = set(args.case) - {c.name for c in cases}
        if unknown:
            parser.error("unknown cases: " + ", ".join(sorted(unknown)))
        cases = [c for c in cases if c.name in args.case]
    cases = [c for n, c in enumerate(cases) if n % shard_count == shard_index]
    mechanisms, multis = args.mechanisms.split(","), args.multi.split(",")
    if any(m not in MODES for m in mechanisms) or any(m not in READ_MODES for m in multis):
        parser.error("invalid mechanism/multi-read mode")
    options = vars(args)
    jobs = [(c, m, r, options) for c in cases for m in mechanisms for r in multis]
    begin = time.monotonic()
    results = []
    output = (gzip.open(args.output, "xt") if args.output.endswith(".gz") else open(args.output, "x")) if args.output else None
    try:
        if args.jobs == 1:
            iterator = map(run_job, jobs)
            pool = None
        else:
            pool = concurrent.futures.ProcessPoolExecutor(max_workers=args.jobs)
            iterator = pool.map(run_job, jobs)
        for result in iterator:
            results.append(result)
            reachable = "-" if result["expected"] == "CHECK" else {"REACHABLE": "R", "UNREACHABLE": "U", "UNKNOWN": "?"}[result["target_status"]]
            print(f'{result["case"]:32s} {result["mechanism"]:11s} {result["multi"]:11s} '
                  f'{reachable} states={result["states"]:8d} dead={result["deadlock_states"]:5d} '
                  f'bad={result["bad_outcomes"]:4d} missing={result["axiom_allowed_but_not_operational"]:4d} '
                  f'{result["seconds"]:8.3f}s {result["verdict"]}' +
                  (f' r6={result["r6"]}' if result["r6"] != "connection" else "") +
                  (f' gate={result["gate_rule"]}' if result["gate_rule"] != "G" else "") +
                  (f' raw={result["raw_reads"]}' if result["raw_reads"] != "slot" else ""), flush=True)
        if pool:
            pool.shutdown()
        receipt = {"schema": 1, "argv": sys.argv, "affinity": sorted(os.sched_getaffinity(0)),
            "source_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
            "python": sys.version, "self_tests": tests,
            "wall_seconds": round(time.monotonic() - begin, 6), "results": results}
        if output:
            json.dump(receipt, output, indent=2)
            output.write("\n")
    finally:
        if output:
            output.close()
    if any(r["verdict"] == "INCOMPLETE" for r in results):
        return 2
    if any(r["verdict"] == "FINDING" for r in results):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
