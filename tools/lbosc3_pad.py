#!/usr/bin/env python3
"""Offline type-A twin: PRE key policy on POST's exact text size/layout.

Returns zero at the cold configured-level boundary in each namespace. No ELF is
executed. Function/section tables and every other byte must remain identical.
"""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import subprocess
import source_tokens as cpp

from lbstall_artifacts import Elf
from lbplanner_pad import body, normalized, reorder_drain_reference
from rlfence_artifacts import tables, moved_symbol

ROOT = Path(__file__).resolve().parents[1]
BASE = "db86e5b4a051929c68108d33b1dc358428c59bca"

def save(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n")


PARKWAKE_MONITOR_WAKES = (
    # parkwake (audit F10): the monitor thread rings a parked coordinator after it publishes
    # a PlanReady or an automatic FLIP. These lines carry no policy; they are verified exactly,
    # removed, and the original complete-body proof of monitor_controllers then applies.
    ("""    // This thread publishes automatic FLIPs and LB plans to a coordinator IO that may be parked,
    // and owns no ring to wake it with. A wake-only ring (msg_ring under io_uring; the target's
    // mailbox under epoll) is created at the first such publication; a failed init leaves the
    // coordinator's park timeout as before.
    Ring wake_ring;
    int wake_ring_state = 0; // 0 untried, 1 ready, -1 unavailable
    auto wake = [&](uint32_t tid) {
        Ring* target = tid < nthreads() ? thread(tid).ring() : nullptr;
        if (!target) return;
        if (!wake_ring_state) wake_ring_state = wake_ring.init(8) ? 1 : -1;
        if (wake_ring_state < 0) return;
        if (wake_ring.msg_to(*target, ur_tag(UrKind::Wake, nullptr))) wake_ring.submit_and_reap();
        wake_ring.for_each_cqe([](io_uring_cqe*) {});
    };""", ""),
    ("if (lb_controller_tick(tid, now_ms)) wake(lb_coordinator()); // PlanReady",
     "(void)lb_controller_tick(tid, now_ms);"),
    ("const uint64_t flip_epoch_before = flip_epoch();", ""),
    ("""// A new automatic FLIP holds every IO's dispatch until its coordinator runs.
            if (flip_epoch() != flip_epoch_before) wake(flip_coordinator());""", ""),
)


def outside_parkwake_wakes(text):
    text = cpp.Source(text)
    for added, original in PARKWAKE_MONITOR_WAKES:
        added = cpp.Source(added)
        assert text.count(added) == 1, ("parkwake monitor wake inventory changed", added[:48])
        text = text.replace(added, original)
    return normalized(text)


def source_proof():
    def old(path):
        return subprocess.check_output(["git", "show", BASE + ":" + path], cwd=ROOT, text=True)
    # splitout: the proofs compare the tomokv-split view (tomokv folds the split branches away).
    planner = cpp.split_build_view(cpp.read(ROOT / "src/core/lbplanner.cc"))
    def outside_config_transition(text, expected):
        # cfgfix adds the same cold admission exclusion to both policy arms.
        # Verify exactly those gates, then retain the original complete-body
        # proof. This comparison applies when no CONFIG transition is active;
        # the patched binary itself keeps every exclusion in place.
        gate = "cfgfix_control_busy(*this) || "
        assert text.count(gate) == expected, "CONFIG admission gate inventory changed"
        return text.replace(gate, "", expected) if expected else text
    candidate = body(planner, "lb_controller_tick")
    candidate = outside_config_transition(candidate, 3)
    level = "    const int32_t damping = lbosc3_level(cfg_.key_lb_damping);\n"
    assert candidate.count(level) == 1
    candidate = candidate.replace(level, "")
    begin = candidate.index("/* TOMO_TOOL_ANCHOR lbosc3-admission */")
    end = candidate.spans("if (key_admitted) {", begin)[0][1]
    candidate = candidate[:begin] + """            if (update_streak(std::max(weight_ratio, byte_ratio), lb_policy_->key_jitter,
                              lb_bucket_hot_streak_, executors.size())) {""" + candidate[end:]
    band = """                const double band = damping && lb_policy_->key_damping
                    ? lb_policy_->key_damping->fire_band.load(std::memory_order_relaxed)
                    : lb_policy_->key_jitter.band(executors.size());"""
    assert candidate.count(band) == 1
    candidate = candidate.replace(band, "                const double band = lb_policy_->key_jitter.band(executors.size());")
    found = """                        const bool found = damping
                            ? lbosc3_best_incremental_move(shard_items, executors,
                                  demand_hot, memory_hot, choice, band)
                            : weighted_lb_best_incremental_move(shard_items, executors,
                                  demand_hot, memory_hot, choice);
                        if (!found) {"""
    assert candidate.count(found) == 1
    candidate = candidate.replace(found, """                        if (!weighted_lb_best_incremental_move(
                                shard_items, executors, demand_hot, memory_hot, choice)) {""")
    original = body(old("src/core/lbplanner.cc"), "lb_controller_tick")
    assert normalized(candidate) == normalized(original), "zero policy does not restore PRE controller"
    weighted = cpp.read(ROOT / "src/core/weighted_lb.h")
    assert normalized(body(weighted, "weighted_lb_best_incremental_move")) == normalized(
        body(old("src/core/weighted_lb.h"), "weighted_lb_best_incremental_move")), "PRE search changed"
    for name in ("lb_consume_plan", "monitor_controllers", "lb_controller_tick_pad"):
        candidate_body = outside_config_transition(body(planner, name), int(name == "lb_consume_plan"))
        reference = body(old("src/core/lbplanner.cc"), name)
        if name == "monitor_controllers":
            candidate_body = outside_parkwake_wakes(candidate_body)
        else:
            reference = reorder_drain_reference(reference, consume=name == "lb_consume_plan")
        assert normalized(candidate_body) == normalized(reference), name
    assert normalized(body(planner, "lbosc3_level")) == normalized("{ return configured; }")
    return {"base": BASE, "zero_policy_equals_pre": True,
            "scope": "Both arms retain CONFIG exclusion and reorder drain guards around the PRE key policy",
            "cfgfix_admission_gates": {"lb_controller_tick": 3, "lb_consume_plan": 1},
            "parkwake_monitor_wakes": len(PARKWAKE_MONITOR_WAKES),
            "pre_planner_sha256": hashlib.sha256(normalized(original).encode()).hexdigest()}


def plan(source):
    elf = Elf(source)
    assert elf.kind != 1, "PAD requires a linked executable"
    functions = [s for s in elf.functions().values()
                 if s["name"].startswith("_ZN") and "12lbosc3_level" in s["name"]]
    assert len(functions) in (1, 2), "PAD missing or cloned policy boundary"
    if source.name == "tomokv" or source.name.startswith("tomokv-"):
        assert len(functions) == 2, "PAD must cover both production namespaces"
    patches = []
    for symbol in functions:
        assert symbol["name"].startswith(("_ZN4tomo12lbosc3_level", "_ZN8tomo_db012lbosc3_level")), "PAD unknown namespace"
        raw = elf.body(symbol)
        skip = 4 if raw.startswith(b"\xf3\x0f\x1e\xfa") else 0
        replacement = bytes.fromhex("31 c0 c3")  # xor eax,eax; ret (policy zero)
        assert len(raw) >= skip + len(replacement), "PAD policy bypass too short"
        section = elf.sections[symbol["sec"]]
        offset = section[4] + symbol["value"] - section[3] + skip
        patches.append({"symbol": symbol["name"], "address": symbol["value"] + skip,
                        "offset": offset, "before": raw[skip:skip + len(replacement)].hex(),
                        "after": replacement.hex()})
    return {"kind": "A: PRE placement behaviour with POST text size/layout",
            "source_sha256": hashlib.sha256(elf.data).hexdigest(),
            "source_proof": source_proof(), "patches": sorted(patches, key=lambda p: p["address"])}


def verify(source, output, expected, independent=True):
    if independent:
        assert expected == plan(source), "PAD inventory changed"
    before, after = Elf(source), Elf(output)
    assert before.sections == after.sections, "PAD section table moved"
    assert before.symbols == after.symbols, "PAD symbol table moved"
    restored = bytearray(after.data)
    for patch in expected["patches"]:
        at = patch["offset"]
        old, new = bytes.fromhex(patch["before"]), bytes.fromhex(patch["after"])
        assert restored[at:at + len(new)] == new, "PAD policy bypass missing"
        restored[at:at + len(old)] = old
    assert bytes(restored) == before.data, "PAD unplanned byte change"


def make_pad(source, output, receipt):
    assert source.resolve() != output.resolve(), "PAD must be a separate copy"
    receipt.mkdir(parents=True, exist_ok=True)
    expected = plan(source)
    save(receipt / "planned-patches.json", expected)
    before = Elf(source)
    changed = bytearray(before.data)
    for patch in expected["patches"]:
        at = patch["offset"]
        new = bytes.fromhex(patch["after"])
        changed[at:at + len(new)] = new
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(changed)
    output.chmod(0o755)
    verify(source, output, expected)
    a, b = tables(before, receipt, "POST"), tables(Elf(output), receipt, "PAD-A")
    assert a["function_table_sha256"] == b["function_table_sha256"]
    assert a["section_table_sha256"] == b["section_table_sha256"]
    controls = []
    for patch in expected["patches"]:
        broken = bytearray(changed)
        at, old = patch["offset"], bytes.fromhex(patch["before"])
        broken[at:at + len(old)] = old
        controls.append(("missing-" + patch["symbol"], broken, "PAD policy bypass missing"))
    controls.append(("moved-symbol", moved_symbol(changed, before, expected["patches"][0]["symbol"]),
                     "PAD symbol table moved"))
    broken = bytearray(changed)
    broken[before.sections[before.names.index(".text")][4]] ^= 1
    controls.append(("unrelated-byte", broken, "PAD unplanned byte change"))
    outcomes = {}
    broken_path = output.with_name(output.name + ".NEVER-RUN")
    try:
        for name, broken, message in controls:
            broken_path.write_bytes(broken)
            broken_path.chmod(0o600)
            try:
                verify(source, broken_path, expected, independent=False)
            except AssertionError as error:
                assert str(error) == message, (name, str(error))
                outcomes[name] = {"rejected": True, "assertion": message}
            else:
                raise AssertionError(("PAD accepted negative", name))
    finally:
        broken_path.unlink(missing_ok=True)
    save(receipt / "proof.json", {"kind": expected["kind"], "post": a, "pad": b,
         "exact_function_and_section_tables": True, "all_other_bytes_identical": True,
         "changed_bytes": sum(x != y for x, y in zip(before.data, changed)), "controls": outcomes})
    for path in receipt.glob("*.tsv"):
        with gzip.GzipFile(filename=str(path) + ".gz", mode="wb", mtime=0) as stream:
            stream.write(path.read_bytes())
        path.unlink()
    print("PASS LBOSC3 PAD-A: exact function/section tables, PRE source closure,",
          len(expected["patches"]), "policy bypasses,", len(outcomes), "negative controls")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("receipt", type=Path)
    args = parser.parse_args()
    make_pad(args.source, args.output, args.receipt)
