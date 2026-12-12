#!/usr/bin/env python3
"""Serverless witnesses and clause-deletion controls; never launch tomokv.

emit writes isolated header overlays under build/. Mutants compile the same test
source against an altered production clause, not a different expected answer.
check accepts only exit 1 plus the specific assertion, never a crash or timeout.
"""
import argparse
import hashlib
import json
from pathlib import Path
import source_tokens as cpp
import subprocess

ROOT = Path(__file__).resolve().parents[1]
POLICY = "src/core/wb_rule.h"
IO = "src/core/io_loop.h"

# name: (group, file, exact source, replacement, case, required assertion)
MUTANTS = {
    'group-fragment': ("completion", "src/core/wblat.h", "(op.wb_route_shard & kScatter) && local->scatter_queued", "false && local->scatter_queued", "wblat", "finished scatter participants cannot trigger busy-owner escape"),
    'group-boundary': ("completion", "src/core/wblat.h", 'if (prefix.boundary != head) return send(Decision::Complete, prefix.boundary);', '/* removed complete-group release */', "wblat", "R1/R3/R4: later group's ready prefix cannot extend or join a normal hold"),
    'group-drain': ("completion", "src/core/wblat.h", 'rob_drain_cut = {&c.rob(), send_end};', 'rob_drain_cut = {&c.rob(), c.rob().dispatch_id()};', "wblat", "R1/R3/R4: later group's ready prefix cannot extend or join a normal hold"),
    'group-slow': ("completion", "src/core/wblat.h", 'if (tail.wb_group_valid && unfinished_slow(c, tail.wb_group, hole, group_limit))', 'if (false)', "wblat", 'R2a: any unfinished slow command in the same group releases prefix'),
    'group-first-hole': ("completion", "src/core/wblat.h", 'if (tail.wb_group_valid && unfinished_slow(c, tail.wb_group, hole, group_limit))', 'if (rob.at(hole).wb_class == Heavy && tail.wb_group_valid && unfinished_slow(c, tail.wb_group, hole, group_limit))', "wblat", 'R2a: any unfinished slow command in the same group releases prefix'),
    'group-busy': ("completion", "src/core/wblat.h", 'if (tail.wb_group_valid && busy_owner(c, tail.wb_group, hole, group_limit))', 'if (false)', "wblat", 'R2b: busy owner releases ordinary prefix'),
    'group-bytes': ("completion", "src/core/wblat.h", 'if (staged >= kWbufInline || prefix.bytes >= 16384)', 'if (false)', "wblat", 'staged escape exact boundary'),
    'group-cursor': ("completion", "src/core/wblat.h", 'if (prefix.head != head) { prefix = {};', 'if (true) { prefix = {};', "wblat", 'held visits never re-walk Done prefix'),
    'group-owner-word': ("completion", "src/core/wblat.h", 'thread->slow.running.store(1, std::memory_order_seq_cst);', 'thread->slow.running.store(0, std::memory_order_seq_cst);', "wblat", 'slow start is visible at the park recheck'),
    "deadline-round-down": ("completion", POLICY, "(remaining_us + 999) / 1000", "remaining_us / 1000", "deadlines", "park discounts elapsed pass work before rounding"),
    "deadline-latest": ("completion", POLICY, "std::min(park_wait_us, remaining_us)", "remaining_us", "deadlines", "earliest deferred connection wins regardless of FIFO order"),
    "deadline-reset": ("phase", POLICY, "loop.wb_clock_.park_wait_us = UINT32_MAX;", "/* removed deadline reset */", "progress", "expired insufficient prefix removes deadline"),
    "knob-small-ignored": ("completion", POLICY, "const bool complete = n <= small_pipe", "const bool complete = n <= kSmallPipe", "knobs", "only a young finite hole arms a deadline"),
    "knob-unbounded-ignored": ("completion", POLICY, "if (complete && cfg.complete_wait_us != 0)", "if (complete)", "knobs", "only a young finite hole arms a deadline"),
    "knob-unbounded-wrap": ("completion", POLICY, "c.wb_wait_set(young);", "c.wb_wait_set(true);", "knobs", "only a young finite hole arms a deadline"),
    "small-early": ("completion", POLICY, "const bool complete = n <= small_pipe", "const bool complete = n < small_pipe", "table", "bounded decision table"),
    "small-late": ("completion", POLICY, "const bool complete = n <= small_pipe", "const bool complete = n <= small_pipe + 1", "table", "bounded decision table"),
    "visits-early": ("completion", POLICY, "clock.now_us - op.wb_dispatch_us <= wait_us(cfg, clock)", "clock.now_us - op.wb_dispatch_us < wait_us(cfg, clock)", "table", "bounded decision table"),
    "visits-late": ("completion", POLICY, "clock.now_us - op.wb_dispatch_us <= wait_us(cfg, clock)", "clock.now_us - op.wb_dispatch_us <= wait_us(cfg, clock) + 1", "table", "bounded decision table"),
    "serve-reset": ("completion", POLICY, "c->wb_wait_clear();", "/* removed serve reset */", "lifetime-serve", "dead exit resets revisit flag"),
    "complete-units": ("completion", POLICY, "if (!complete && units >= kWbufInline)", "if (units >= kWbufInline)", "exits", "units do not early serve while completing"),
    "clock-restart": ("completion", POLICY, "const bool young = clock.now_us - op.wb_dispatch_us", "op.wb_dispatch_us = clock.now_us; const bool young = clock.now_us - op.wb_dispatch_us", "cohorts", "old second cohort releases first cohort"),
    "cohort-old-done": ("completion", POLICY, "clock.now_us - op.wb_dispatch_us <= wait_us(cfg, clock)", "clock.now_us - rob.at(head).wb_dispatch_us <= wait_us(cfg, clock)", "cohorts", "young second cohort merges after old first cohort"),
    "latency-resample": ("completion", POLICY, "op.wb_latency_sample = false;", "/* removed sample consumption */", "learning", "each operation sampled once"),
    "deadline-park": ("phase", POLICY, "clock.defer_for(wait_us(cfg, clock) - (clock.now_us - op.wb_dispatch_us));", "/* removed deadline */", "progress", "young finite deferral arms a deadline"),
    "scatter-exit": ("policy", POLICY, "if (op.zc_ptr && op.zc_shard == Op::kScatterStateMarker) return verdict(Reason::Other);", "/* removed scatter exit */", "markers", "Done scatter enters ordinary serve"),
    "fastpath": ("policy", POLICY, "if (n <= 1)", "if (false)", "fastpath", "fast path reads no staging or slots"),
    "staged-clause": ("policy", POLICY, "if (bytes >= kWbufInline) return verdict(Reason::Units);\n    size_t units = bytes;", "if (false) return verdict(Reason::Units);\n    size_t units = bytes;", "staged", "staged byte threshold"),
    "staged-source": ("policy", POLICY, "c.buffered_output_bytes()", "c.fill_buf().size()", "staged", "staged fill/send remainder/segments"),
    "submitted": ("policy", POLICY, "c.send_inflight() ? c.fill_buf().size() : c.buffered_output_bytes()", "c.buffered_output_bytes()", "submitted", "submitted bytes excluded"),
    "done-bytes": ("policy", POLICY, "units += std::min(raw, kWbReplyUnit);", "units += 0;", "bytes", "Done prefix byte threshold"),
    "unit-clause": ("policy", POLICY, "if (!complete && units >= kWbufInline) return verdict(Reason::Units);", "/* removed unit escape */", "bytes", "Done prefix byte threshold"),
    "large-clause": ("policy", POLICY, "if (bytes >= kWbLargeBytes) return verdict(Reason::Large);", "/* removed large escape */", "bytes", "Done prefix large-byte escape"),
    "spill": ("policy", POLICY, "return op.reply.size() +", "return 0 +", "bytes", "spill/direct/borrow including CRLF"),
    "direct": ("policy", POLICY, "code_bytes(op) : op.direct_len", "code_bytes(op) : 0", "bytes", "spill/direct/borrow including CRLF"),
    "borrow": ("policy", POLICY, "size_t(op.zc_len) + 2", "0", "bytes", "spill/direct/borrow including CRLF"),
    "crlf": ("policy", POLICY, "size_t(op.zc_len) + 2", "size_t(op.zc_len)", "bytes", "spill/direct/borrow including CRLF"),
    "no-sum": ("policy", POLICY, "units += std::min(raw, kWbReplyUnit);", "units = std::min(raw, kWbReplyUnit);", "accumulation", "Done prefix bytes accumulate across slots"),
    "floor": ("policy", POLICY, "n * kPolicyFraction.num + kPolicyFraction.den - 1", "n * kPolicyFraction.num", "fraction", "bounded hybrid for every n=1..64, prefix and count"),
    "whole": ("policy", POLICY, "(n * kPolicyFraction.num + kPolicyFraction.den - 1) / kPolicyFraction.den", "n", "fraction", "bounded hybrid for every n=1..64, prefix and count"),
    "hole": ("policy", POLICY, "!= OpState::Done) {", "!= OpState::Done) { ++prefix; continue;", "holes", "first hole stops fraction and bytes"),
    "marker": ("policy", POLICY, "op.zc_ptr && op.zc_shard >= 0", "op.zc_ptr", "markers", "retire-state poison is not payload"),
    "code": ("policy", POLICY, "op.reply_code_ ? code_bytes(op)", "op.reply_code_ ? 0", "codes", "coded lengths match production encoder"),
    "relaxed": ("policy", POLICY,
                "op.state.load(std::memory_order_acquire) != OpState::Done",
                "op.state.load(std::memory_order_relaxed) != OpState::Done",
                "acquire", "Done load must acquire"),
    "pre-read": ("policy", POLICY,
                 "if (op.state.load(std::memory_order_acquire) != OpState::Done) {",
                 "(void)reply_bytes(op);\n        if (op.state.load(std::memory_order_acquire) != OpState::Done) {",
                 "acquire", "reply field read before Done acquire"),
    "walk-tail": ("policy", POLICY, "while (prefix < threshold)", "while (prefix < n)", "acquire", "walk exits at successful fraction"),
    "budget": ("phase", POLICY, "const size_t serve_budget = ready_now", "const size_t serve_budget = 16", "fused-budget", "exact mode-specific budget"),
    "rotation": ("phase", POLICY, "loop.pending_serve_.push_back(c);\n                continue;", "/* removed rotation */\n                continue;", "fifo", "deferred rotation preserves order"),
    "head": ("phase", POLICY, "loop.pending_serve_.push_back(c);\n                continue;", "loop.pending_serve_.push_front(c);\n                continue;", "fifo", "younger eligible passes deferred head"),
    "pin": ("phase", POLICY, "loop.pending_serve_.push_back(c);\n                continue;", "c->set_serve_pending(false);\n                loop.pending_serve_.push_back(c);\n                continue;", "fifo", "deferred lifetime pins kept"),
    "capture": ("phase", POLICY, "visits < ready_now", "true", "capture", "callback cannot extend captured visit count"),
    "visit": ("phase", POLICY, "visits < ready_now", "visits <= ready_now", "fifo", "deferred rotation preserves order"),
    "dead": ("phase", POLICY, "!c->dead() && defer(*c, loop.wb_config_, &reason, loop.wb_clock_)", "defer(*c, loop.wb_config_, &reason, loop.wb_clock_)", "dead", "dead entry removed and unpinned"),
    "work": ("phase", POLICY, "if (held) {", "if (held) { ++work;", "progress", "young finite deferral permits parking"),
    "split-policy": ("split-phase", POLICY, "!c->dead() && defer(*c, loop.wb_config_, &reason, loop.wb_clock_)", "false", "split-policy", "2s uses exact composite fraction"),
    "split-budget": ("split-phase", POLICY, "const size_t serve_budget = ready_now", "const size_t serve_budget = 16", "split-budget", "exact mode-specific budget"),
    "split-aof": ("split-phase", IO, "if (!aof.reply_gate_ready(aof_gate_target_)) {\n                    aof.register_send_gate_wait(self_->id());\n                    return work;", "if (false) {\n                    aof.register_send_gate_wait(self_->id());\n                    return work;", "split-aof", "AOF refusal precedes composite selection"),
    "split-ex": ("stages", "src/core/ex_loop.h",
                 "template <uint32_t BatchOps = kGenthreadExBatchOps,\n              bool IofusedPrivateQueue = false>\n    uint32_t drain_tasks(",
                 "template <uint32_t BatchOps = 2 * kGenthreadExBatchOps,\n              bool IofusedPrivateQueue = false>\n    uint32_t drain_tasks(",
                 "split-ex", "default split EX chunk remains 32"),
    "parse": ("stages", IO, "sig.ops - batch_start_ops >= BatchOps", "sig.ops - batch_start_ops >= 2 * BatchOps", "fused-parse", "unchanged parser quantum"),
}


def emit(name, output):
    _, file, old, new, _, _ = MUTANTS[name]
    output.mkdir(parents=True, exist_ok=True)
    # Only changed core headers are copied; every other path names the real source.
    core = output / "src/core"
    core.mkdir(parents=True, exist_ok=True)
    for path in (ROOT / "src").iterdir():
        dest = output / "src" / path.name
        if path.name != "core" and not dest.exists(): dest.symlink_to(path)
    for path in (ROOT / "src/core").iterdir():
        dest = core / path.name
        if dest.exists() or dest.is_symlink(): dest.unlink()
        if path == ROOT / file:
            source = cpp.read(path)
            assert source.count(old) == 1, (name, "mutation site changed", source.count(old))
            dest.write_text(source.replace(old, new))
        elif not dest.exists(): dest.symlink_to(path)


def check(group, build, controls=True):
    rows = []
    def run(binary, case, negative=None, extra=()):
        result = subprocess.run([str(binary), case, *extra], capture_output=True, text=True, timeout=45)
        expected = 1 if negative else 0
        marker = f"FAIL wb-rule {case}: {negative}" if negative else f"PASS wb-rule {case}"
        passed = result.returncode == expected and marker in result.stdout + result.stderr
        rows.append(dict(binary=str(binary), sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                         case=case, extra=extra, expected_exit=expected, exit=result.returncode,
                         required=marker, passed=passed, stdout=result.stdout, stderr=result.stderr))
        print(f"{'PASS' if passed else 'FAIL'} {group} {binary.name} {case} {' '.join(extra)}", flush=True)
        if not passed: print(result.stdout + result.stderr, flush=True)
    for ns in ("", "db0-"):
        if group == "policy":
            for case in ("fastpath", "fraction", "staged", "submitted", "bytes", "holes", "markers", "codes", "acquire"):
                run(build / f"wb-rule-{ns}unit", case)
        elif group == "phase":
            for extra in ((), ("r7",)):
                for case in ("fused-budget", "fastpath", "fifo", "capture", "dead", "progress"):
                    run(build / f"wb-rule-{ns}phase-unit", case, extra=extra)
        elif group == "stages":
            for case in ("split-ex", "split-ex-unmasked", "split-ex-timed", "fused-parse", "split-parse"):
                run(build / f"wb-rule-{ns}phase-unit", case)
        else:
            schedules = ((),)
            for extra in schedules:
                for case in ("split-budget", "split-dead", "split-policy", "split-fastpath",
                             "split-fifo", "split-capture", "split-progress", "split-chunk", "split-aof", "split-capture-multi"):
                    run(build / f"wb-rule-{ns}phase-unit", case, extra=extra)
    for name, (kind, _, _, _, case, assertion) in MUTANTS.items():
        if controls and kind == group:
            for extra in ((),):
                run(build / "wb-rule-controls" / name / "unit", case, assertion, extra)
    # Shared PHASE 2 lifecycle controls must fail in physical split too.
    if controls and group == "split-phase":
        for name in ("rotation", "head", "pin", "capture", "visit", "dead", "work", "deadline-park", "deadline-reset"):
            *_, case, assertion = MUTANTS[name]
            run(build / "wb-rule-controls" / name / "unit", "split-" + case, assertion)
    receipt = build / f"wb-rule-{group}{"" if controls else "-positive"}-proofs.json"
    receipt.write_text(json.dumps(rows, indent=2) + "\n")
    if not all(row["passed"] for row in rows): raise SystemExit(1)
    print(f"PASS wb-rule {group}: {len(rows)}/{len(rows)} strict outcomes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    emit_parser = sub.add_parser("emit")
    emit_parser.add_argument("name", choices=MUTANTS)
    emit_parser.add_argument("output", type=Path)
    check_parser = sub.add_parser("check")
    check_parser.add_argument("group", choices=("policy", "phase", "stages", "split-phase"))
    check_parser.add_argument("--build", type=Path, default=ROOT / "build")
    check_parser.add_argument("--positive-only", action="store_true", help="isolated study arm only; gate always includes controls")
    args = parser.parse_args()
    if args.command == "emit": emit(args.name, args.output)
    else: check(args.group, args.build.resolve(), not args.positive_only)
