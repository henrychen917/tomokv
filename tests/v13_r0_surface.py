#!/usr/bin/env python3
"""Exercise only the standalone registry, ACL, parser and placement units, never main."""
import argparse
from collections import defaultdict
import gzip
import json
import os
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory


ROOT = Path(__file__).resolve().parents[1]
DOC = ROOT / "tests/fixtures/surface"  # the command surface of 1.2.3, the last with split mode
C1 = ROOT / "build/r0/c1"
SUFFIXES = ("", "-db0", "-strict", "-strict-db0")
ERROR = "unknown argument '--flip-auto' (see --help)"


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


def registry(unit, scratch):
    funcs = defaultdict(list)
    for line in subprocess.check_output(["nm", "--defined-only", unit], text=True).splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[1] in ("T", "t", "W", "w"):
            funcs[int(fields[0], 16)].append(fields[2])
    for armed in (0, 1):
        rows = subprocess.check_output([unit, str(armed), scratch / "test.acl"], text=True)
        for row in rows.splitlines():
            parts = row.split("\t")
            if parts[0] == "cmd":
                for i in range(len(parts) - 7, len(parts), 2):
                    names = funcs[int(parts[i])]
                    require(names, row)
                    parts[i] = ",".join(sorted(names))
            yield "\t".join([unit.name, str(armed), *parts])


def expected_rows(parent):
    for row in parent:
        image, armed, kind, *rest = row.split("\t")
        if ((kind == "cmd" and rest[:2] == ["199", "FLIP"]) or
                (kind == "meta" and rest[0] == "flip")):
            continue
        if kind in ("hole", "stale"):
            require(rest[-1] == "1", "wrong c1 control " + row)
            rest[-1] = "0"
        yield "\t".join([image, armed, kind, *rest])


def ordinals(parent):
    image = [line.split("\t")[2:] for line in parent if line.startswith("r0-registry\t0\t")]
    ids = [(int(row[1]), row[2]) for row in image if row[0] == "cmd"]
    require([i for i, _ in ids] == list(range(245)), "c1 IDs")
    require(len({n for _, n in ids}) == 245, "c1 names")
    require([n for _, n in ids[197:202]] == ["CONFIG", "DEBUG", "FLIP", "INFO", "SELECT"]
            and ids[-1] == (244, "PFDEBUG"), "c1 ordinals")
    require(sum(row[0] == "meta" for row in image) == 341, "metadata count")
    for suffix in SUFFIXES:
        for armed in "01":
            rows = [line.split("\t")[2:] for line in parent
                    if line.startswith(f"r0-registry{suffix}\t{armed}\t")]
            for kind, size in (("cmd", 245), ("meta", 341), ("hole", 3), ("stale", 2)):
                require(sum(r[0] == kind for r in rows) == size, (suffix, armed, kind))
            require(ids == [(int(r[1]), r[2]) for r in rows if r[0] == "cmd"], "IDs differ")
    return "id\tc1\tprojected\n" + "".join(
        f"{i}\t{name}\t{name if i != 199 else '-'}\n" for i, name in ids)


def compare(ref, test):
    return ref == test


def registry_controls(ref):
    for key, replacement in [("200\tINFO", "199\tINFO"), ("244\tPFDEBUG", None)]:
        mod = ref.copy()
        index, = [i for i, row in enumerate(mod)
                  if row.startswith(f"r0-registry\t0\tcmd\t{key}\t")]
        if replacement is None:
            mod.pop(index)
        else:
            mod[index] = mod[index].replace(key, replacement)
        require(not compare(ref, mod), "undetected injection " + key)
    print("independent controls rejected shifted INFO and missing PFDEBUG")


def parser(binary, scratch):
    cases = {}
    for mode in ("", "1s", "fused", "2s", "split"):
        args = ["--shards", "16"]
        if mode:
            args += ["--thread-mode", mode]
        cases["mode " + (mode or "default")] = (args, 16 if mode in ("", "1s", "fused") else 0)
    cases["ratio"] = (["--ratio", "6:2"], 0)
    cases["auto"] = (["--shards", "-1"], 64)
    allowed = sorted(os.sched_getaffinity(0))[:8]
    require(len(allowed) == 8, "placement fixture needs eight leased CPUs")
    place = ",".join(f"{'ifid' if i > 3 else 'ex'}@{allowed[i]}" for i in reversed(range(8)))
    for n in (1, 256):
        homes = ",".join(f"{i}:{7 - i % 8}" for i in range(n))
        args = ["--place", place, "--shards", str(n), "--shard-home", homes]
        if n == 256:
            args += ["--net-incoming-cpu", "0", "--no-pin"]
        cases[f"reversed {n}"] = (args, n)
    for item in json.loads((DOC / "feature.json").read_text()):
        for i, args in enumerate(item["argv"]):
            cases[f'feature {item["c1_ordinal"]}.{i}'] = (args, 0 if item["error"] else 16)
    for key, (argv, count) in cases.items():
        for surface in ("cli", "file"):
            args = argv.copy()
            if surface == "file":
                dest = scratch / "case.conf"
                dest.write_text("".join(" ".join(args[i:i+2])[2:] + "\n"
                                        for i in range(0, len(args), 2)))
                args = ["file", dest]
            p = subprocess.run([binary, *args], capture_output=True, text=True, timeout=10)
            require(p.returncode in (0, 1), (key, surface, p))
            if count:
                reverse = "reversed" in key
                cpus = ",".join(map(str, reversed(allowed) if reverse else allowed))
                homes = "".join(f" {7 - i % 8 if reverse else i % 8}" for i in range(count))
                options = dict(zip(argv[::2], argv[1::2]))
                knobs = (("rl", "read-local", 0), ("client", "client-lb", 1),
                         ("reorder", "reorder", 0), ("atomic", "atomic", 1),
                         ("key", "key-lb", 1), ("incoming", "net-incoming-cpu", 1))
                effect = "".join(f" {k}={options.get('--' + opt, default)}"
                                 for k, opt, default in knobs)
                expected = f"{cpus} shards={count} pin={int(count != 256)}{homes}{effect}\n"
                require(p.returncode == 0 and not p.stderr and p.stdout == expected,
                        (key, surface, p))
                ok = True
            elif "--flip-auto" in argv:
                refusal = (p.stderr == ERROR + "\n" if surface == "cli" else
                           p.stderr.endswith("\n" + ERROR + "\n"))
                ok = p.returncode == 1 and not p.stdout and refusal
            else:
                ok = (p.returncode == 1 and not p.stdout and bool(p.stderr)
                      and not re.search(r"FLIP|tomokv-split", p.stderr))
            yield dict(case=key, surface=surface, argv=argv, rc=p.returncode, stdout=p.stdout,
                       stderr=p.stderr, projected_match=ok)


def targets(text):
    return re.findall(r"(?m)^[^#\n]*(?:tomokv-split|asan-split|tsan-split)[^#\n]*", text)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--tree", type=Path, default=C1)
    action = cli.add_mutually_exclusive_group()
    action.add_argument("--freeze", type=Path, help="new output directory for the c1 baseline")
    action.add_argument("--check", action="store_true", help="require fused-only projection")
    args = cli.parse_args()
    build = args.tree.resolve() / "build"
    with TemporaryDirectory(dir=build) as tmp:
        rows = [row for suffix in SUFFIXES
                for row in registry(build / ("r0-registry" + suffix), Path(tmp))]
        cases = list(parser(build / "r0-config", Path(tmp)))
    receipt = json.dumps(cases, indent=2) + "\n"
    if args.freeze:
        require(args.tree.resolve() == C1, "only archive c1 can be frozen")
        names = ordinals(rows)
        args.freeze.mkdir()
        (args.freeze / "ordinals.tsv").write_text(names)
        (args.freeze / "parser.json").write_text(receipt)
        data = ("\n".join(rows) + "\n").encode()
        (args.freeze / "registry.tsv.gz").write_bytes(gzip.compress(data, mtime=0))
    source = args.freeze or DOC
    parent = gzip.decompress((source / "registry.tsv.gz").read_bytes()).decode().splitlines()
    require(ordinals(parent) == (source / "ordinals.tsv").read_text(), "c1 manifest drift")
    projection = list(expected_rows(parent))
    registry_controls(projection)
    source_text = (args.tree / "Makefile").read_text()
    clean = "\n".join(line for line in source_text.splitlines() if not targets(line))
    require(not targets(clean) and targets(clean + "\ntomokv-split:\n\t@true\n"), "target control")
    print("reinstated tomokv-split target rejected by source scan")
    print(f"{len(rows)} registry/ACL rows across 4 images x 2 read-local settings")
    failed = [f'{c["case"]}/{c["surface"]}' for c in cases if not c["projected_match"]]
    print(f"{len(cases) - len(failed)}/{len(cases)} parser cases match projected behavior")
    if args.check:
        ok = compare(projection, rows)
        print(f"projected registry/ACL match={ok}, obsolete Makefile hits={len(targets(source_text))}")
        if failed:
            print("parser mismatches", ", ".join(failed))
        return int(not ok or bool(failed) or bool(targets(source_text)))
    require(compare(parent, rows) and receipt == (source / "parser.json").read_text(),
            "c1 registry or transcript drift")
    print("exact parent replay passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
