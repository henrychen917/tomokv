#!/usr/bin/env python3
"""Measured gate inputs, never tolerances or experiment definitions.

The config cannot waive a live quiet, stability, saturation or workload check.
Floors bind the cell parameters AND placement that produced them: a different
shape becomes unpinned and must be calibrated again. Historical observations
without enough provenance remain visible but cannot certify a current floor.
"""
import argparse
from dataclasses import asdict, is_dataclass, replace
from datetime import datetime
import hashlib
import json
import math
from pathlib import Path
import re
import sys
import time

from abba_saturation import saturation_exempt
from abba_ceiling import CEILING_STATUSES, campaign_verdict, validate_ceiling_plan

DEFAULT = Path(__file__).with_name("gate_measurements.json")
SHAPE = ("mode", "read_local", "overlap", "reorder", "op", "depth", "conns", "atomic", "score", "mix")
AXES = ("server_physical", "server_smt", "load_physical", "load_smt", "split_ratio")
OPTIONAL_SHAPE = ("data_bytes", "server_flags", "dbs", "poll", "keys", "client_flags")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def provenance(value, label):
    require(isinstance(value, dict) and set(value) == {"when", "how"} and
            all(isinstance(v, str) and v.strip() for v in value.values()),
            f"{label}: measurement requires when/how provenance")


def validate_shape(value):
    """Accept exactly the workload axes emitted by shape(), with cell grammar."""
    require(isinstance(value, dict) and set(SHAPE) <= set(value) <= set(SHAPE + OPTIONAL_SHAPE),
            "invalid measurement shape fields")
    for name, minimum in (("data_bytes", 1), ("dbs", 0), ("keys", 0)):
        require(type(value.get(name, minimum)) is int and value.get(name, minimum) >= minimum,
                f"invalid measurement shape {name}")
    for name in ("server_flags", "poll", "client_flags"):
        require(isinstance(value.get(name, ""), str), f"invalid measurement shape {name}")
    from abbagate import cell_options
    names = dict(server_flags="srv", dbs="dbs", poll="poll", keys="keys", client_flags="cli")
    cell_options([f"{option}={value[name]}" for name, option in names.items() if value.get(name)])


def load(path=DEFAULT):
    value = json.loads(Path(path).read_text())
    fields = {"schema", "box", "geometries", "reference_binary", "load_floors"}
    require(set(value) in (fields, fields | {"ceiling_loads"})
            and value["schema"] == 1, "unknown measured config fields/schema")
    box = value["box"]
    require(set(box) == {"physical_cores", "smt_siblings", "memtier_instance_ceiling_ops_per_second"},
            "unknown box measurement; tolerances do not belong in config")
    for name, record in box.items():
        require(set(record) == {"value", "provenance"}, f"unknown box field: {name}")
        provenance(record["provenance"], name)
    count, groups = box["physical_cores"]["value"], box["smt_siblings"]["value"]
    require(type(count) is int and count > 0 and isinstance(groups, list) and len(groups) == count,
            "invalid measured physical-core count/SMT map")
    flattened = [cpu for group in groups for cpu in group]
    require(all(group and group == sorted(set(group)) for group in groups) and
            all(type(cpu) is int and cpu >= 0 for cpu in flattened) and
            len(flattened) == len(set(flattened)), "invalid measured SMT sibling map")
    ceiling = box["memtier_instance_ceiling_ops_per_second"]["value"]
    require(isinstance(ceiling, list) and len(ceiling) == 2 and
            all(type(v) is int and v > 0 for v in ceiling) and ceiling[0] <= ceiling[1],
            "invalid observed memtier instance ceiling")
    require(set(value["geometries"]) == {"correctness", "abba"}, "unknown geometry family")
    for family, budgets in value["geometries"].items():
        for budget, record in budgets.items():
            require(re.fullmatch(r"[1-9][0-9]*", budget) and
                    set(record) == {"io", "ex", "provenance"} and
                    all(type(record[k]) is int and record[k] > 0 for k in ("io", "ex")) and
                    record["io"] + record["ex"] == int(budget), f"invalid {family} ratio for {budget} threads")
            provenance(record["provenance"], f"{family}/{budget}")
    reference = value["reference_binary"]
    require(set(reference) == {"path", "commit", "sha256", "provenance"} and
            isinstance(reference["path"], str) and reference["path"] and
            re.fullmatch("[0-9a-f]{40}", reference["commit"]) and
            re.fullmatch("[0-9a-f]{64}", reference["sha256"]), "invalid reference binary identity")
    provenance(reference["provenance"], "reference binary")
    for ident, floor in value["load_floors"].items():
        fields = {"instances", "shape", "geometry", "instrument_sha256", "status", "observed_rate", "observed_busy", "provenance"}
        require(set(floor) in (fields, fields | {"variance_pin"})
                and type(floor["instances"]) is int and floor["instances"] > 0 and
                floor["status"] in ("calibrated", "historical-unverified"),
                f"{ident}: invalid load-floor fields")
        validate_shape(floor["shape"])
        provenance(floor["provenance"], ident)
        require(not floor["provenance"]["how"].startswith("abbagate --pin;") or "variance_pin" in floor,
                f"{ident}: invalid load-floor fields (missing variance evidence)")
        require(floor["status"] != "calibrated" or isinstance(floor["geometry"], dict) and
                set(floor["geometry"]) == set(AXES) and isinstance(floor["instrument_sha256"], str) and
                re.fullmatch("[0-9a-f]{64}", floor["instrument_sha256"]),
                f"{ident}: calibrated floor lacks placement/instrument identity")
        if floor["status"] == "calibrated":
            for name, unit in (("observed_rate", "ops_per_second"), ("observed_busy", "percent")):
                observation = floor[name]
                require(isinstance(observation, dict) and set(observation) == {"unit", "order", "values"} and
                        observation["unit"] == unit and observation["order"] in (["A", "B", "B", "A"], ["B"]) and
                        isinstance(observation["values"], list) and
                        len(observation["values"]) == len(observation["order"]) and
                        all(type(v) in (int, float) and math.isfinite(v) and v >= 0
                            for v in observation["values"]),
                        f"{ident}: calibrated floor lacks its measured {name} samples")
            require(floor["observed_rate"]["order"] == floor["observed_busy"]["order"],
                    f"{ident}: rate and occupancy observations use different calibration designs")
        if "variance_pin" in floor:
            from abbagate import select_variance_pin
            evidence = floor["variance_pin"]
            result = select_variance_pin(evidence)
            require(floor["status"] == "calibrated" and result["status"] == "PIN" and
                    evidence["limits"] == result["limits"] and
                    evidence["selected_instances"] == result["selected_instances"] == floor["instances"],
                    f"{ident}: invalid load-floor fields (variance evidence does not authorize pin)")
            sample = evidence["trials"][-1]["samples"][-1]
            require(floor["observed_rate"] == dict(unit="ops_per_second", order=sample["order"], values=sample["rates"]) and
                    floor["observed_busy"] == dict(unit="percent", order=sample["order"], values=sample["busy_pct"]),
                    f"{ident}: invalid load-floor fields (observations differ from pin null)")
    for ident, plan in value.get("ceiling_loads", {}).items():
        validate_ceiling_plan(plan)
        require(ident not in value["load_floors"], f"{ident}: ceiling observation also claims a load floor")
    return value


def ratio(family, threads, measurements=None):
    measurements = load() if measurements is None else measurements
    record = measurements["geometries"][family].get(str(threads))
    require(record is not None, f"no reviewed {family} io:ex ratio for {threads} server threads; "
            "record the measured geometry in gate_measurements.json, never derive it from a core range")
    return f"{record['io']}:{record['ex']}"


def shape(cell):
    cell = asdict(cell) if is_dataclass(cell) else cell
    result = {key: cell[key] for key in SHAPE}
    # Old floor records imply 64 B. A private size sweep must not borrow their pin
    # or share a pin across sizes, even with an unchanged instrument and cell ID.
    if cell.get("data_bytes", 64) != 64:
        result["data_bytes"] = cell["data_bytes"]
    # Database selection, boot flags and monitoring change the experiment even
    # with the same cell ID. Never borrow a db0/no-poller calibration for them.
    for key in ("server_flags", "dbs", "poll", "keys", "client_flags"):
        if cell.get(key):
            result[key] = cell[key]
    return result


def geometry(environment):
    return {key: environment[key] for key in AXES}


def instrument_digest(root=DEFAULT.parent.parent):
    from abba_instrument import instrument_fingerprint
    return instrument_fingerprint(root)["sha256"]


def apply_floor(cell, measurements=None, placement=None, instrument_sha256=None):
    measurements = load() if measurements is None else measurements
    fields = asdict(cell) if is_dataclass(cell) else cell
    if saturation_exempt(fields):
        return cell  # Preserve latency workload geometry; never apply a throughput PIN.
    floor = measurements["load_floors"].get(fields["id"])
    valid = (floor is not None and floor["status"] == "calibrated" and
             shape(floor["shape"]) == shape(fields) and (placement is None or floor["geometry"] == placement))
    if valid:
        # The cell's flags do not describe MGET key count, value bytes, keyspace,
        # generation pattern or service-blocker size. Bind the full instrument's
        # transitive code as well. Changing any of it conservatively recalibrates;
        # importing config DATA does not alter this code-only fingerprint.
        valid = floor["instrument_sha256"] == (instrument_sha256 or instrument_digest())
    count, ceiling_status = (floor["instances"] if valid else 0), ""
    plan = measurements.get("ceiling_loads", {}).get(fields["id"])
    if not valid and plan is not None and shape(plan["shape"]) == shape(fields) and (
            placement is None or plan["geometry"] == placement) and (
            plan["instrument_sha256"] == (instrument_sha256 or instrument_digest())):
        validate_ceiling_plan(plan)
        count, ceiling_status = plan["instances"], plan["status"]
    return (replace(cell, instances=count, ceiling_status=ceiling_status) if is_dataclass(cell) else
            {**cell, "instances": count, "ceiling_status": ceiling_status})


def configured_reference(commit, measurements=None):
    measurements = load() if measurements is None else measurements
    record = measurements["reference_binary"]
    require(record["commit"] == commit,
            f"configured reference {record['commit']} differs from last push {commit}; review the reference identity")
    path = Path(record["path"])
    require(path.is_file() and sha256(path) == record["sha256"],
            f"configured reference digest mismatch/unavailable: {path}")
    return path, {**record, "source": "gate_measurements.json", "ref": "origin/HEAD"}


def validate_fast_calibration(report, fingerprint):
    """A short, single-arm ladder can authorize rate PINs or validated EXEMPT rows.

    Keep this separate from ABBA validation: fabricating four copies of one run
    would invent repeatability and could accidentally certify a standing null.
    Every retained rung is checked before any config entry is changed.
    """
    from abbagate import Cell, LADDER
    from abba_evidence import number, utc_seconds, validate_quiet, validate_workload_evidence
    from abba_instrument import validate_fingerprint
    from abba_saturation import replay_saturation, require_saturation_window, SATURATION_FLOOR
    from load_calibration import select_calibration_floor
    require(isinstance(report, dict) and report.get("schema") == 1 and
            report.get("run_kind") == "load-calibration" and report.get("verdict") in ("PIN", "EXEMPT", "CEILING-LIMITED") and
            report.get("complete") is True, "fast calibration did not complete with PIN/EXEMPT evidence")
    require(report.get("process_cleanup") == {"complete": True, "remaining": 0},
            "calibration owned processes are unreaped")
    require(report.get("measurement_valid") is False and report.get("normal_gate_eligible") is False and
            report.get("comparison_trusted") is False and report.get("order") == ["B"] and
            not report.get("null_control") and not report.get("standing_null") and not report.get("error") and
            report.get("statistical_verdict") not in ("PASS", "FAIL"),
            "fast calibration must remain ineligible for comparison and null verdicts")
    require(validate_fingerprint(report.get("instrument_fingerprint")) == fingerprint["sha256"],
            "fast calibration instrument differs")
    require(report.get("window_seconds") == 10, "fast calibration changed its 10-second search window")
    now = time.time()
    started = utc_seconds(report.get("started_utc"))
    elapsed = number(report.get("elapsed_seconds"), "calibration elapsed seconds", positive=True)
    require(started <= now and started + elapsed <= now + 1,
            "calibration timestamps are incomplete or in the future")
    candidate = report.get("candidate")
    require(isinstance(candidate, dict) and re.fullmatch(r"[0-9a-f]{64}", candidate.get("sha256", "")),
            "calibration lacks its candidate binary identity")
    source = report.get("cell_source")
    require(isinstance(source, dict) and isinstance(source.get("text"), str) and
            hashlib.sha256(source["text"].encode()).hexdigest() == source.get("sha256") and
            type(source.get("total_cells")) is int and source["total_cells"] > 0,
            "calibration lacks its measured cell source")
    environment = report.get("environment")
    require(isinstance(environment, dict) and environment.get("python_runtime") == fingerprint["python"],
            "calibration Python environment differs")
    for field in ("server_cpus", "load_cpus", "server_physical", "load_physical"):
        cpus = environment.get(field)
        require(isinstance(cpus, list) and cpus and all(type(cpu) is int and cpu >= 0 for cpu in cpus)
                and len(cpus) == len(set(cpus)), "invalid calibration CPU allocation: " + field)
    require(not set(environment["server_cpus"]) & set(environment["load_cpus"]) and
            len(environment["server_physical"]) <= 32, "invalid calibration CPU allocation")
    require(type(environment.get("load_instance_ceiling")) is int and
            0 < environment["load_instance_ceiling"] <= len(environment["load_physical"]),
            "invalid calibration instance ceiling")
    for field in ("uname", "memtier_sha256", "memtier_version", "keys", "data_bytes", "key_pattern", "split_ratio"):
        require(environment.get(field), "missing calibration environment: " + field)
    require(environment.get("population_by_arm") == {"B": "wire"},
            "fast calibration must populate its single measured arm once over the wire")
    qstart, qend = validate_quiet(report.get("quiet_box"), environment, now=now,
                                  started=started, elapsed=elapsed)
    rows = report.get("cells")
    coverage = report.get("coverage")
    require(isinstance(rows, list) and rows and all(isinstance(row, dict) for row in rows) and
            isinstance(coverage, dict), "empty or malformed calibration campaign")
    ids = [row.get("cell", {}).get("id") for row in rows]
    require(all(isinstance(ident, str) and ident for ident in ids) and len(ids) == len(set(ids)) and
            coverage.get("ids") == ids and coverage.get("count") == len(ids) and len(ids) <= source["total_cells"],
            "calibration is incomplete: observed cell IDs differ from requested coverage")
    require(report["verdict"] == campaign_verdict(rows),
            "all-exempt calibration cannot claim imported throughput floors")
    require(report.get("subset") != "full" or report.get("only") or len(ids) == source["total_cells"],
            "full calibration coverage is incomplete")
    windows = 0.
    for row in rows:
        cell = Cell(**row["cell"])
        require(row.get("status") in (("EXEMPT",) if saturation_exempt(cell) else ("PIN", *CEILING_STATUSES)) and
                not row.get("error") and not row.get("reason"), f"{cell.id}: failed calibration cell")
        rounds = row.get("rounds")
        require(isinstance(rounds, list) and rounds, f"{cell.id}: unreached calibration ladder")
        pids = set()
        for index, block in enumerate(rounds):
            runs = block.get("runs")
            require(isinstance(runs, list) and len(runs) == 1 and isinstance(runs[0], dict),
                    f"{cell.id}: calibration needs exactly one measurement per rung")
            run = runs[0]
            require(run.get("arm") == "B" and run.get("complete") is True and not run.get("error") and
                    run.get("calibration_only") is True and run.get("population_reused") is (index > 0),
                    f"{cell.id}: incomplete single-arm or repeated-population measurement")
            require(type(run.get("pid")) is int and run["pid"] > 0 and
                    run.get("artifacts") == f"{cell.id}/n{block['instances']}-{index + 1}-B",
                    f"{cell.id}: calibration never booted or retained its measured server")
            pids.add(run["pid"])
            for field in ("rate", "latency_ms", "commands", "window_seconds"):
                number(run.get(field), "calibration " + field, positive=True)
            require(run["window_seconds"] >= report["window_seconds"], "shortened calibration measurement")
            require(number(run.get("busy_pct"), "calibration busy percent") <= 100,
                    "invalid calibration busy percent")
            layout = run.get("load_layout")
            require(isinstance(layout, list) and all(isinstance(item, dict) and
                    isinstance(item.get("cpus"), list) for item in layout) and
                    set(cpu for item in layout for cpu in item["cpus"]) == set(environment["load_cpus"]),
                    "calibration generator layout differs from the granted load CPUs")
            saturation = replay_saturation(run.get("saturation"), floor_pct=SATURATION_FLOOR,
                mode=cell.mode, thread_count=len(environment["server_cpus"]))
            require_saturation_window(saturation, run)
            validate_workload_evidence(cell, run, report=report)
            windows += run["window_seconds"]
        require(len(pids) == 1, f"{cell.id}: calibration rebooted between load rungs")
        ceiling = min(environment["load_instance_ceiling"], cell.conns, len(environment["load_physical"]))
        selection = select_calibration_floor(replace(cell, instances=0, ceiling_status=""), rounds, ceiling=ceiling)
        require((selection["status"] == "EXEMPT") is saturation_exempt(cell),
                f"{cell.id}: invalid calibration exemption")
        require(selection["measurement_valid"] and
                selection["status"] == row["status"],
                f"{cell.id}: no measured saturation plateau with higher-capacity confirmation")
        if selection["status"] in CEILING_STATUSES:
            ladder = sorted(n for n in set(LADDER) | {ceiling} | ({cell.instances} if cell.instances else set())
                            if n <= ceiling)
            require(row.get("selection") == selection and
                    [block["instances"] for block in rounds] == row.get("load_ladder") == ladder,
                    f"{cell.id}: ceiling observation differs from replay or ladder is incomplete")
    require(qend - qstart >= windows, "quiet observer did not span every calibration window")


def import_calibration(path, measurements, cells):
    # Recompute the mathematical selection; trusting a serialized PASS would let an
    # edited summary promote an unsaturated or incomplete measurement to a floor.
    from abbagate import Cell, ORDER, select_load_floor
    from abba_evidence import validate_measurements, validate_null
    from abba_instrument import instrument_fingerprint
    path = Path(path).resolve()
    content = path.read_bytes()
    report = json.loads(content)
    fingerprint = instrument_fingerprint(DEFAULT.parent.parent)
    if report.get("run_kind") == "variance-pin":
        return import_variance_pin(report, path, content, measurements, cells, fingerprint)
    # Load selection alone cannot certify an instrument: an explicit failed null,
    # a failed depth-1 row, a shortened measurement, or incomplete quiet coverage
    # must reject the entire import too. Reuse the normal report validator.
    fast = report.get("run_kind") == "load-calibration"
    if fast:
        validate_fast_calibration(report, fingerprint)
    else:
        validate_measurements(report, now=time.time(), expected_instrument=fingerprint)
        if report["run_kind"] == "null-control":
            validate_null(report, now=time.time())
        require(report.get("escalate") is True, "floor import requires an explicit --escalate campaign")
    datetime.fromisoformat(report["started_utc"].replace("Z", "+00:00"))
    placement = geometry(report["environment"])
    instrument = fingerprint["sha256"]
    report_digest = hashlib.sha256(content).hexdigest()
    require(placement["split_ratio"] == ratio("abba", len(report["environment"]["server_cpus"]), measurements),
            "calibration ratio differs from reviewed config")
    current = {cell.id: cell for cell in cells}
    require(report.get("cells"), "empty calibration campaign")
    require([row["cell"]["id"] for row in report["cells"]] == report["coverage"]["ids"],
            "calibration is incomplete: observed cell IDs differ from requested coverage")
    updates, ceiling_updates = {}, {}
    for row in report["cells"]:
        cell = Cell(**row["cell"])
        require(cell.id in current and shape(current[cell.id]) == shape(cell), f"{cell.id}: cell shape changed since calibration")
        require(row.get("instrument_valid", True) and not row.get("error"), f"{cell.id}: invalid measurement row")
        if fast:
            from load_calibration import select_calibration_floor
            ceiling = min(report["environment"]["load_instance_ceiling"], cell.conns,
                          len(report["environment"]["load_physical"]))
            selection = select_calibration_floor(replace(cell, instances=0, ceiling_status=""), row["rounds"], ceiling=ceiling)
        else:
            selection = select_load_floor(replace(cell, instances=0), row["rounds"])
        require(selection["measurement_valid"] and selection["status"] in
                (("EXEMPT",) if saturation_exempt(cell) else ("PIN", *CEILING_STATUSES) if fast else ("CONFIRMED",)),
                f"{cell.id}: no measured saturation plateau with higher-capacity confirmation")
        if saturation_exempt(cell):
            continue  # Validated EXEMPT is evidence, never an imported throughput floor.
        if selection["status"] in CEILING_STATUSES:
            ceiling_updates[cell.id] = dict(instances=selection["ceiling_evidence"]["instances"],
                shape=shape(cell), geometry=placement, instrument_sha256=instrument,
                status=selection["status"], evidence=selection["ceiling_evidence"],
                calibration_sha256=report_digest, binary_sha256=report["candidate"]["sha256"],
                provenance=dict(when=report["started_utc"], how=f"abbagate --calibrate; {path}; "
                    f"sha256={report_digest}; identical-arm ceiling control only; saturation UNPROVEN"))
            continue
        count = selection["lowest_tested_qualifying_instances"]
        selected_runs = row["rounds"][selection["selected_index"]]["runs"]
        # Keep actual observations, including arm order and units, next to the
        # floor. A fast search stores one B sample; never manufacture ABBA repeats
        # or imply that a calibration measured repeatability. Every verdict still
        # rechecks productive-role saturation and derives its own threshold.
        order = ["B"] if fast else list(ORDER)
        method = "--calibrate (single-arm, persistent server, PIN only)" if fast else "--escalate"
        binaries = (f"candidate={report['candidate']['sha256']}" if fast else
                    f"reference={report['reference']['sha256']}; candidate={report['candidate']['sha256']}")
        updates[cell.id] = dict(instances=count, shape=shape(cell), geometry=placement,
            instrument_sha256=instrument, status="calibrated",
            observed_rate=dict(unit="ops_per_second", order=order,
                               values=[run["rate"] for run in selected_runs]),
            observed_busy=dict(unit="percent", order=order,
                               values=[run["busy_pct"] for run in selected_runs]),
            provenance={"when": report["started_utc"],
            "how": f"abbagate {method}; {path}; sha256={report_digest}; {binaries}; "
                   f"lowest tested qualifying instances={count}; confirmation={selection['confirmation_instances']}"})
    require(updates or ceiling_updates or all(saturation_exempt(row["cell"]) for row in report["cells"]),
            "calibration contains no deep-pipeline load floors")
    # All-or-nothing import: a red/invalid later cell must not silently salvage an
    # earlier campaign prefix. Stored floors never change the live ABBA tolerances.
    measurements["load_floors"].update(updates)
    for ident in updates:
        measurements.get("ceiling_loads", {}).pop(ident, None)
    if ceiling_updates:
        measurements.setdefault("ceiling_loads", {}).update(ceiling_updates)
        for ident in ceiling_updates:
            measurements["load_floors"].pop(ident, None)
    return sorted(updates.keys() | ceiling_updates.keys())


def import_variance_pin(report, path, content, measurements, cells, fingerprint):
    from abbagate import Cell, variance_pin_evidence
    require(report.get("schema") == 1 and report.get("verdict") == "PIN" and report.get("complete") is True and
            all(report.get(flag) is False for flag in ("measurement_valid", "normal_gate_eligible", "comparison_trusted")) and
            not report.get("reason") and not report.get("error") and report.get("instrument_fingerprint") == fingerprint,
            "variance pin did not complete with the current instrument")
    calibration = report.get("rate_calibration")
    validate_fast_calibration(calibration, fingerprint)
    placement = geometry(calibration["environment"])
    require(placement["split_ratio"] == ratio("abba", len(calibration["environment"]["server_cpus"]), measurements),
            "pin ratio differs from reviewed config")
    rows = report.get("cells")
    require(isinstance(rows, list) and len(rows) == len(calibration["cells"]) and rows,
            "variance pin has incomplete cell coverage")
    current, updates = {cell.id: cell for cell in cells}, {}
    for row, rate_row in zip(rows, calibration["cells"]):
        require(row.get("cell") == rate_row["cell"], "variance pin changed rate-search cell")
        cell = Cell(**row["cell"])
        require(cell.id in current and shape(current[cell.id]) == shape(cell), f"{cell.id}: pin cell shape changed")
        evidence = variance_pin_evidence(calibration, rate_row, row["noise_reports"], row["trials"], fingerprint)
        require(evidence == row.get("pin") and evidence["selected_instances"] is not None,
                f"{cell.id}: variance pin has no qualifying rung or edited evidence")
        sample = evidence["trials"][-1]["samples"][-1]
        updates[cell.id] = dict(instances=evidence["selected_instances"], shape=shape(cell), geometry=placement,
            instrument_sha256=fingerprint["sha256"], status="calibrated", variance_pin=evidence,
            observed_rate=dict(unit="ops_per_second", order=sample["order"], values=sample["rates"]),
            observed_busy=dict(unit="percent", order=sample["order"], values=sample["busy_pct"]),
            provenance=dict(when=calibration["started_utc"], how=f"abbagate --pin; {path}; "
                f"sha256={hashlib.sha256(content).hexdigest()}; binary={evidence['binary_sha256']}; "
                f"rate instances={evidence['rate_instances']}; confirmation={evidence['confirmation_instances']}; "
                f"variance instances={evidence['selected_instances']}"))
    # No partial import if a later cell or any unselected pilot/trial is invalid.
    measurements["load_floors"].update(updates)
    return sorted(updates)


def write_calibration(path, cells, config=DEFAULT):
    """The CLI and --pin share the same validated, atomic ledger writer."""
    config = Path(config)
    measurements = load(config)
    updated = import_calibration(path, measurements, cells)
    if not updated:
        return []  # All-exempt campaigns leave config bytes and load plans intact.
    temporary = config.with_suffix(".json.tmp")
    try:
        temporary.write_text(json.dumps(measurements, indent=2) + "\n")
        load(temporary)
        temporary.replace(config)
    finally:
        temporary.unlink(missing_ok=True)
    return updated


def self_test():
    import copy
    import tempfile
    import unittest

    class Measurements(unittest.TestCase):
        def setUp(self):
            self.config = load()
            self.cell = {"id": "unit", "mode": "1s", "read_local": 1, "overlap": 1,
                         "reorder": 1, "op": "GET", "depth": 32, "conns": 512,
                         "atomic": 1, "score": "rate", "mix": "-", "instances": 0}
            self.placement = dict(server_physical=list(range(32)), server_smt=[],
                load_physical=list(range(32, 128)), load_smt=list(range(160, 256)), split_ratio="16:16")
            self.config["load_floors"]["unit"] = dict(instances=4, shape=shape(self.cell), geometry=self.placement,
                instrument_sha256=instrument_digest(),
                status="calibrated",
                observed_rate=dict(unit="ops_per_second", order=["A", "B", "B", "A"], values=[100] * 4),
                observed_busy=dict(unit="percent", order=["A", "B", "B", "A"], values=[99.9] * 4),
                provenance={"when": "2026-09-11", "how": "synthetic negative control"})

        def test_shape_changes_invalidate_every_axis(self):
            self.assertEqual(apply_floor(self.cell, self.config, self.placement)["instances"], 4)
            for key in SHAPE:
                changed = {**self.cell, key: "changed"}
                self.assertEqual(apply_floor(changed, self.config, self.placement)["instances"], 0, key)

        def test_optional_axes_round_trip_floor_and_ceiling_data(self):
            import copy
            from abba_ceiling import ceiling_observation
            axes = [dict(server_flags="--net-io epoll"),
                    dict(server_flags="--databases 16", dbs=16), dict(poll="info1hz"),
                    dict(keys=40000), dict(client_flags="--expiry-range=1-10")]
            axes.append({**axes[1], **axes[2], **axes[3], **axes[4]})
            for axis in axes:
                with self.subTest(axis=axis), tempfile.TemporaryDirectory() as directory:
                    cell = {**self.cell, "op": "SET", **axis}
                    config = copy.deepcopy(self.config)
                    config["load_floors"]["unit"]["shape"] = shape(cell)
                    path = Path(directory) / "config.json"
                    path.write_text(json.dumps(config))
                    loaded = load(path)
                    self.assertEqual(apply_floor(cell, loaded, self.placement)["instances"], 4)
                    self.assertEqual(apply_floor(self.cell, loaded, self.placement)["instances"], 0)
                    plan = dict(instances=4, shape=shape(cell), geometry=self.placement,
                        instrument_sha256=instrument_digest(), status="LOADGEN-BOUND",
                        calibration_sha256="a" * 64, binary_sha256="b" * 64,
                        provenance=dict(when="synthetic", how="schema regression"),
                        evidence=ceiling_observation([
                            dict(instances=2, rate=100, worker_threads=2, saturation_pct=50),
                            dict(instances=4, rate=150, worker_threads=4, saturation_pct=60)], 4))
                    config["load_floors"].pop("unit")
                    config["ceiling_loads"] = {"unit": plan}
                    path.write_text(json.dumps(config))
                    self.assertEqual(load(path)["ceiling_loads"]["unit"], plan)
                    for bad in (dict(unknown=1), dict(keys=-1), dict(dbs=True), dict(poll="info2hz"),
                                dict(server_flags="--port 45800"), dict(client_flags="--threads=999")):
                        plan["shape"] = {**shape(cell), **bad}
                        path.write_text(json.dumps(config))
                        with self.assertRaises(ValueError):
                            load(path)

        def test_value_sizes_cannot_share_a_load_floor(self):
            sized = {**self.cell, "data_bytes": 256}
            self.assertEqual(apply_floor(sized, self.config, self.placement)["instances"], 0)
            self.config["load_floors"]["unit"]["shape"] = shape(sized)
            self.assertEqual(apply_floor(sized, self.config, self.placement)["instances"], 4)
            self.assertEqual(apply_floor(self.cell, self.config, self.placement)["instances"], 0)
            self.assertEqual(apply_floor({**sized, "data_bytes": 1024}, self.config,
                                        self.placement)["instances"], 0)

        def test_geometry_changes_invalidate(self):
            for key in AXES:
                changed = {**self.placement, key: "changed"}
                self.assertEqual(apply_floor(self.cell, self.config, changed)["instances"], 0, key)

        def test_historical_unknown_geometry_cannot_pin(self):
            self.config["load_floors"]["unit"]["status"] = "historical-unverified"
            self.assertEqual(apply_floor(self.cell, self.config)["instances"], 0)

        def test_workload_code_change_invalidates_unchanged_cell_flags(self):
            self.assertEqual(apply_floor(self.cell, self.config, self.placement,
                instrument_sha256="0" * 64)["instances"], 0)

        def test_ratio_has_no_core_count_fallback(self):
            self.assertEqual(ratio("correctness", 8, self.config), "6:2")
            self.assertEqual(ratio("abba", 32, self.config), "16:16")
            with self.assertRaisesRegex(ValueError, "no reviewed"):
                ratio("correctness", 32, self.config)

        def test_unknown_fields_and_missing_provenance_fail(self):
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "config.json"
                for mutate in (lambda v: v.update(tolerance=100),
                               lambda v: v["box"]["physical_cores"].pop("provenance"),
                               lambda v: v["load_floors"]["unit"].update(observed_rate=None),
                               lambda v: v["load_floors"]["unit"]["observed_busy"]["values"].pop(),
                               lambda v: v["load_floors"]["unit"]["observed_rate"].update(unit="percent"),
                               lambda v: v["load_floors"]["unit"]["observed_busy"].update(values=[float("nan")] * 4)):
                    value = copy.deepcopy(self.config)
                    mutate(value)
                    path.write_text(json.dumps(value))
                    with self.assertRaises(ValueError):
                        load(path)

        def test_reference_digest_mutation_fails(self):
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "reference"
                path.write_bytes(b"reference")
                self.config["reference_binary"].update(path=str(path), sha256=sha256(path))
                commit = self.config["reference_binary"]["commit"]
                self.assertEqual(configured_reference(commit, self.config)[0], path)
                path.write_bytes(b"different executable")
                with self.assertRaisesRegex(ValueError, "digest mismatch"):
                    configured_reference(commit, self.config)

        def test_variance_pin_schema_rejects_hand_edited_count_limits_and_evidence(self):
            from abbagate import PIN_METHOD, ORDER, LADDER, select_variance_pin
            def sample(n, sequence, rates):
                return dict(instances=n, order=list(ORDER), rates=rates, busy_pct=[99.] * 4,
                            saturation_pct=[99.] * 4, report_sha256=f"{sequence:064x}")
            evidence = dict(schema=1, method=PIN_METHOD, rate_instances=1, confirmation_instances=2,
                binary_sha256="a" * 64, ladder=list(LADDER), limits=None, selected_instances=None,
                noise=[sample(16, 1, [100, 103, 99, 100]), sample(16, 2, [100, 99, 103, 100])],
                trials=[dict(instances=1, samples=[sample(1, i, [100] * 4) for i in (3, 4)])])
            result = select_variance_pin(evidence)
            evidence.update(limits=result["limits"], selected_instances=result["selected_instances"])
            floor = self.config["load_floors"]["unit"]
            floor.update(instances=1, variance_pin=evidence,
                         observed_busy=dict(unit="percent", order=list(ORDER), values=[99.] * 4))
            floor["provenance"]["how"] = "abbagate --pin; synthetic unit witness"
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "config.json"
                path.write_text(json.dumps(self.config))
                self.assertEqual(load(path), self.config)
                for mutate in (
                        lambda f: f.update(instances=8),
                        lambda f: f.update(note="instances 1 -> 8"),
                        lambda f: f.pop("variance_pin"),
                        lambda f: f["variance_pin"].update(selected_instances=8),
                        lambda f: f["variance_pin"]["limits"].update(absolute_delta_pct=20),
                        lambda f: f["variance_pin"]["trials"].clear(),
                        lambda f: f["variance_pin"]["trials"][0]["samples"].pop(),
                        lambda f: f["observed_rate"]["values"].__setitem__(1, 500)):
                    broken = copy.deepcopy(self.config)
                    mutate(broken["load_floors"]["unit"])
                    path.write_text(json.dumps(broken))
                    with self.assertRaises(ValueError):
                        load(path)

        def test_fast_calibration_import_is_pin_only_and_replays_every_rung(self):
            from abbagate import Cell, load_layout
            from abba_evidence import validate_measurements
            from abba_instrument import instrument_fingerprint
            from _abba_test_fixtures import saturation_record, quiet_record, workload_record
            cell = Cell(**self.cell)
            started = "2026-09-10T00:00:00Z"
            epoch = datetime.fromisoformat(started.replace("Z", "+00:00")).timestamp()
            fingerprint = instrument_fingerprint(DEFAULT.parent.parent)
            load_cpus = self.placement["load_physical"] + self.placement["load_smt"]
            rounds = []
            for index, count in enumerate((1, 2)):
                rounds.append(dict(instances=count, runs=[dict(arm="B", complete=True,
                    calibration_only=True, population_reused=bool(index), instances=count, pid=123, **workload_record(cell),
                    rate=100., busy_pct=99.9, latency_ms=1., commands=1000,
                    artifacts=f"{cell.id}/n{count}-{index + 1}-B", midpoint_monotonic=6, window_seconds=10.,
                    load_layout=load_layout(load_cpus, count, cell.conns),
                    saturation=saturation_record(cell.mode, window_seconds=10))]))
            source = "synthetic fast calibration cell fixture\n"
            report = dict(schema=1, run_kind="load-calibration", verdict="PIN", complete=True,
                process_cleanup=dict(complete=True, remaining=0),
                measurement_valid=False, normal_gate_eligible=False, comparison_trusted=False,
                order=["B"], window_seconds=10, elapsed_seconds=100, started_utc=started,
                instrument_fingerprint=fingerprint, candidate={"sha256": "a" * 64},
                cell_source=dict(text=source, sha256=hashlib.sha256(source.encode()).hexdigest(), total_cells=1),
                coverage=dict(ids=[cell.id], count=1), cells=[dict(cell=asdict(cell), status="PIN", rounds=rounds)],
                environment={**self.placement, "port": 8700, "server_cpus": list(range(32)),
                    "load_cpus": load_cpus, "python_runtime": fingerprint["python"], "uname": ["synthetic"],
                    "memtier_sha256": "c" * 64, "memtier_version": "fixture", "keys": 2000000,
                    "data_bytes": 64, "key_pattern": "P:P", "population_by_arm": {"B": "wire"},
                    "load_instance_ceiling": 16},
                quiet_box=quiet_record(cpus=list(range(32)) + load_cpus, started_at=epoch,
                    finished_at=epoch + 100, samples=101, window_seconds=10))
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "results.json"
                path.write_text(json.dumps(report))
                imported = copy.deepcopy(self.config)
                self.assertEqual(import_calibration(path, imported, [cell]), [cell.id])
                floor = imported["load_floors"][cell.id]
                self.assertEqual(floor["instances"], 1)
                self.assertEqual(floor["observed_rate"], dict(unit="ops_per_second", order=["B"], values=[100.]))
                self.assertIn("PIN only", floor["provenance"]["how"])
                config_path = Path(directory) / "config.json"
                config_path.write_text(json.dumps(imported))
                self.assertEqual(load(config_path), imported)
                # The exact calibration report may be a measured pin, but must
                # never become a normal gate PASS or a standing null.
                with self.assertRaises(ValueError):
                    validate_measurements(report, now=time.time())
                for mutate in (
                        lambda v: v.update(verdict="PASS"),
                        lambda v: v.update(statistical_verdict="FAIL"),
                        lambda v: v.update(complete=False),
                        lambda v: v.update(measurement_valid=True),
                        lambda v: v.update(normal_gate_eligible=True),
                        lambda v: v.update(comparison_trusted=True),
                        lambda v: v.update(order=["A", "B", "B", "A"]),
                        lambda v: v.update(window_seconds=1),
                        lambda v: v.update(standing_null={"verdict": "PASS"}),
                        lambda v: v["instrument_fingerprint"].update(sha256="0" * 64),
                        lambda v: v["quiet_box"].update(complete=False),
                        lambda v: v["quiet_box"].update(finished_at=epoch + 1),
                        lambda v: v["coverage"]["ids"].append("missing"),
                        lambda v: v["cells"][0]["cell"].update(conns=2048),
                        lambda v: v["cells"][0]["rounds"].pop(),
                        lambda v: v["cells"][0]["rounds"][1]["runs"][0].update(complete=False),
                        lambda v: v["cells"][0]["rounds"][1]["runs"][0].update(calibration_only=False),
                        lambda v: v["cells"][0].update(status="FAIL"),
                        lambda v: v["cells"][0].update(reason="explicit failure"),
                        lambda v: v["cells"][0]["rounds"][1]["runs"][0].update(busy_pct=float("nan")),
                        lambda v: v["cells"][0]["rounds"][1]["runs"][0].update(window_seconds=1),
                        lambda v: v["cells"][0]["rounds"][1]["runs"][0].update(population_reused=False),
                        lambda v: v["cells"][0]["rounds"][1]["runs"][0].update(pid=456),
                        lambda v: v["cells"][0]["rounds"][1]["runs"][0].update(rate=110),
                        lambda v: v["cells"][0]["rounds"][0]["runs"][0].update(
                            saturation=saturation_record(cell.mode, score=1, window_seconds=10)),
                        lambda v: v["cells"][0]["rounds"][1]["runs"].append(
                            copy.deepcopy(v["cells"][0]["rounds"][1]["runs"][0]))):
                    with self.subTest(mutation=mutate):
                        broken, unchanged = copy.deepcopy(report), copy.deepcopy(self.config)
                        mutate(broken)
                        path.write_text(json.dumps(broken))
                        with self.assertRaises(ValueError):
                            import_calibration(path, unchanged, [cell])
                        self.assertEqual(unchanged, self.config)
                # A failed later cell must not salvage the campaign prefix.
                broken = copy.deepcopy(report)
                later = copy.deepcopy(broken["cells"][0])
                later["cell"]["id"] = "later"
                later["rounds"][1]["runs"][0]["complete"] = False
                broken["cells"].append(later)
                broken["coverage"] = dict(ids=[cell.id, "later"], count=2)
                broken["cell_source"]["total_cells"] = 2
                path.write_text(json.dumps(broken))
                unchanged = copy.deepcopy(self.config)
                with self.assertRaises(ValueError):
                    import_calibration(path, unchanged, [cell, replace(cell, id="later")])
                self.assertEqual(unchanged, self.config)

        def test_calibration_import_replays_evidence_and_rejects_mutations(self):
            from abbagate import Cell, load_layout, ORDER, assess
            from abba_instrument import instrument_fingerprint
            from abba_evidence import null_result
            from _abba_test_fixtures import saturation_record, quiet_record, workload_record
            cell = Cell(**self.cell)
            rounds = []
            for count in (1, 2):
                layout = load_layout(self.placement["load_physical"] + self.placement["load_smt"], count, cell.conns)
                rounds.append(dict(instances=count, runs=[dict(arm=arm, rate=100, busy_pct=99.9,
                    saturation=saturation_record(cell.mode), window_seconds=20, midpoint_monotonic=11,
                    complete=True, instances=count, load_layout=layout, latency_ms=1, commands=2000, pid=123,
                    artifacts=f"{cell.id}/n{count}-{index}-{arm}") for index, arm in enumerate(ORDER, 1)]))
            started = "2026-09-10T00:00:00Z"
            epoch = datetime.fromisoformat(started.replace("Z", "+00:00")).timestamp()
            instrument = instrument_fingerprint(DEFAULT.parent.parent)
            load_cpus = self.placement["load_physical"] + self.placement["load_smt"]
            monitored = list(range(32)) + load_cpus
            source = "synthetic cell fixture\n"
            report = dict(schema=1, order=list(ORDER), window_seconds=20, elapsed_seconds=200,
                verdict="PARTIAL", statistical_verdict="PASS", run_kind="comparison", subset="full", only="",
                receipt_harness_sha256="a" * 64, comparison_trusted=False,
                measurement_valid=True, escalate=True, started_utc=started, instrument_fingerprint=instrument,
                cell_source=dict(text=source, sha256=hashlib.sha256(source.encode()).hexdigest(), total_cells=1),
                quiet_box=quiet_record(cpus=monitored, started_at=epoch, finished_at=epoch + 200, samples=201),
                environment={**self.placement, "port": 8700, "server_cpus": list(range(32)), "load_cpus": load_cpus,
                    "python_runtime": instrument["python"], "uname": ["synthetic"], "memtier_sha256": "c" * 64,
                    "memtier_version": "fixture", "keys": 2000000, "data_bytes": 64, "key_pattern": "P:P",
                    "population_by_arm": {"A": "wire", "B": "wire"}},
                candidate={"sha256": "a" * 64}, reference={"sha256": "b" * 64},
                coverage={"ids": [cell.id], "count": 1, "pending_pins": [], "requested_pending_pins": [cell.id]},
                cells=[dict(cell=asdict(cell), rounds=rounds, verdict="PASS", assessment=assess(cell, rounds))])
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "results.json"
                path.write_text(json.dumps(report))
                config = copy.deepcopy(self.config)
                self.assertEqual(import_calibration(path, config, [cell]), [cell.id])
                self.assertEqual(config["load_floors"][cell.id]["instances"], 1)
                self.assertEqual(config["load_floors"][cell.id]["observed_rate"],
                                 dict(unit="ops_per_second", order=list(ORDER), values=[100] * 4))
                self.assertEqual(config["load_floors"][cell.id]["observed_busy"],
                                 dict(unit="percent", order=list(ORDER), values=[99.9] * 4))
                stored = Path(directory) / "config.json"
                stored.write_text(json.dumps(config))
                self.assertEqual(load(stored), config)
                self.assertIn(sha256(path), config["load_floors"][cell.id]["provenance"]["how"])
                for mutate in (
                        lambda v: v.update(measurement_valid=False),
                        lambda v: v.update(verdict="FAIL"),
                        lambda v: v.update(escalate=False),
                        lambda v: v["instrument_fingerprint"].update(sha256="0" * 64),
                        lambda v: v["quiet_box"].update(complete=False),
                        lambda v: v["quiet_box"].update(finished_at=epoch + 1),
                        lambda v: v["coverage"]["ids"].append("missing"),
                        lambda v: v["cells"][0]["cell"].update(conns=2048),
                        lambda v: v["cells"][0]["rounds"].pop(),
                        lambda v: v["cells"][0]["rounds"][1]["runs"][1].update(complete=False),
                        lambda v: v["cells"][0]["rounds"][1]["runs"][1].update(window_seconds=1),
                        lambda v: v["cells"][0]["rounds"][0]["runs"][0].update(
                            saturation=saturation_record(cell.mode, score=1))):
                    broken, unchanged = copy.deepcopy(report), copy.deepcopy(self.config)
                    mutate(broken)
                    path.write_text(json.dumps(broken))
                    with self.assertRaises(ValueError):
                        import_calibration(path, unchanged, [cell])
                    self.assertEqual(unchanged, self.config)
                null = copy.deepcopy(report)
                null["run_kind"] = "null-control"
                null["reference"]["sha256"] = null["candidate"]["sha256"]
                null["null_control"] = null_result(null, now=time.time())
                path.write_text(json.dumps(null))
                self.assertEqual(import_calibration(path, copy.deepcopy(self.config), [cell]), [cell.id])
                null["null_control"]["verdict"] = "FAIL"
                path.write_text(json.dumps(null))
                with self.assertRaisesRegex(ValueError, "null control did not complete and pass"):
                    import_calibration(path, copy.deepcopy(self.config), [cell])
                failed_latency = copy.deepcopy(report)
                p1 = replace(cell, id="latency", depth=1, score="latency")
                failed_latency["cells"].append(dict(cell=asdict(p1), verdict="FAIL"))
                failed_latency["coverage"].update(ids=[cell.id, p1.id], count=2)
                failed_latency["cell_source"]["total_cells"] = 2
                path.write_text(json.dumps(failed_latency))
                with self.assertRaisesRegex(ValueError, "nonpassing ABBA cell: latency"):
                    import_calibration(path, copy.deepcopy(self.config), [cell, p1])

    return 0 if unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(Measurements)).wasSuccessful() else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, default=DEFAULT)
    parser.add_argument("--import-calibration", type=Path)
    parser.add_argument("--cells", type=Path, default=Path(__file__).with_name("headline_cells.txt"))
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if args.import_calibration:
        from abbagate import read_cells
        updated = write_calibration(args.import_calibration, read_cells(args.cells), args.config)
        config = load(args.config)
        floors = [ident for ident in updated if ident in config["load_floors"]]
        ceilings = [ident for ident in updated if ident in config.get("ceiling_loads", {})]
        print("Imported saturated floors: " + (", ".join(floors) or "none"))
        print("Imported ceiling-only controls (no saturated floor): " + (", ".join(ceilings) or "none"))
    else:
        print(json.dumps(load(args.config), indent=2))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (KeyError, ValueError, OSError) as error:
        print(f"gate measurements: {error}", file=sys.stderr)
        sys.exit(1)
