#!/usr/bin/env python3
"""Every test in the tree is run by the gate, or tests/not-in-gate.txt names it with its reason.

  tests/inventory.py              one line per test that nobody accounts for; exit 1 if there is one
  tests/inventory.py --all        one line per test: kind, name, who runs it
  tests/inventory.py --self-test  the check fails when a test is added, or a listed one is gone

What counts as a test: a tests/*.py that can be started (it has a __main__ part, or its body outside of functions
reads the arguments or ends the process; any other file is a library), and a program that a makefile builds from a
tests/*.cc, also by way of a generated source.

Who runs it is read out of the tree. The walk starts at tests/gate.sh without its comments. A word that is the
name of a python file, of a shell script or of a make target leads on to that file's strings (not its comments and
docstrings: they only talk about other tests) or to that target's prerequisites and recipe. An import does not run
the imported file's own checks and leads nowhere. In a name with variables (tests/datafix2_$part.py) each variable
stands for the words of the same file, and the whole name may be such a word (the names of jobs are).

tests/not-in-gate.txt: "PATTERN: reason" per line, PATTERN a shell pattern on the names printed by --all. A pattern
that fits no test, or only tests that the gate runs, is a mistake too: the list says what is true today.
"""
import argparse
import ast
import fnmatch
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LIST = "tests/not-in-gate.txt"
WORD = re.compile(r"[A-Za-z0-9_.+-]+")


def no_comments(text):
    return "\n".join(re.sub(r"(^|\s)#.*", "", line) for line in text.splitlines())


def shell_words(text, names):
    """The words of a shell text, and those of the names that its words with variables can stand for."""
    text = no_comments(text)
    words = set(WORD.findall(text))
    flat = text.replace("\\\n", " ")
    functions = re.findall(r"^(\w+) ?\(\) ?\{(.*?)^\}", text, re.M | re.S)
    for part in set(re.findall(r"[A-Za-z0-9_.+${}-]*\$[A-Za-z0-9_.+${}-]*", text)):
        pieces = re.split(r"\$\{?\w+\}?", part)
        if re.search(r"[${}]", "".join(pieces)):
            continue
        if len("".join(pieces).replace(".py", "").replace("-unit", "")) < 3:    # tests/$b.py: what $b is given
            var = re.search(r"\w+", part[part.index("$"):]).group()
            values = [v for line in re.findall(r"\bfor %s in ([^;]*)" % var, flat) for v in line.split()]
            for held in [v.strip("\"${}") for v in values if "$" in v]:        # for t in $FEATURE_BATTERIES
                values += " ".join(re.findall(r'^ *%s="([^"]*)"' % re.escape(held), flat, re.M)).split()
            for function, body in functions:                                    # the argument of a function
                if part in body and re.search(r"\b%s=\"?\$[1-9]" % var, body):
                    values += re.findall(r"^\s*%s +([\w-]+)" % function, text, re.M)
            words.update({pieces[0] + v + pieces[-1] for v in values} & set(names))
            continue
        shape = re.compile("(.+?)".join(map(re.escape, pieces)))
        for name in names:
            hit = shape.fullmatch(name)
            if hit and (all(value in words for value in hit.groups()) or name.rsplit(".", 1)[0] in words):
                words.add(name)
    return words


def can_be_started(text):
    if re.search(r"""^if __name__ ?== ?['"]__main__['"]""", text, re.M):
        return True
    todo = list(ast.parse(text).body)
    while todo:
        node = todo.pop()
        if isinstance(node, (ast.FunctionDef, ast.ClassDef, ast.Lambda)):
            continue
        if isinstance(node, ast.Attribute) and node.attr in ("argv", "parse_args", "exit") or \
                isinstance(node, ast.Name) and node.id == "SystemExit":
            return True
        todo.extend(ast.iter_child_nodes(node))
    return False


def python_strings(path):
    """The words of a python file's strings, without docstrings and without the help of its options."""
    try:
        tree = ast.parse(path.read_text(errors="replace"))
    except SyntaxError:
        return set()
    skip = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Expr) and isinstance(node.value, ast.Constant):
            skip.add(id(node.value))
        if isinstance(node, ast.keyword) and node.arg in ("help", "description", "epilog"):
            skip.update(id(part) for part in ast.walk(node.value))
    words = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Constant) and isinstance(node.value, str) and id(node) not in skip:
            words.update(WORD.findall(node.value))
    return words


def make_database(root):
    """target -> (prerequisites, recipe text), over Makefile and every makefile that it does not include."""
    main = (root / "Makefile").read_text()
    included = set(re.findall(r"^-?include\s+(\S+)", main, re.M))
    extra = [str(p.relative_to(root)) for d in ("tests", "tools") for p in sorted((root / d).glob("*.mk"))
             if str(p.relative_to(root)) not in included]
    rules = {}
    for files in [[]] + [[name] for name in extra]:
        args = ["make", "-pqrR", "-f", "Makefile"] + [a for name in files for a in ("-f", name)] + ["no-such-target"]
        env = {k: v for k, v in os.environ.items() if k not in ("MAKEFLAGS", "MAKELEVEL", "MFLAGS")}
        env["LC_ALL"] = "C"
        out = subprocess.run(args, cwd=root, env=env, capture_output=True, text=True, errors="replace").stdout
        target = None
        for line in out.splitlines():
            if line.startswith("\t"):
                if target:
                    rules[target][1].append(line.strip())
                continue
            hit = re.match(r"^([^#%\t =:][^=:%]*?)::?(?: (?!.*:?= )(.*))?$", line)
            if hit:
                target = hit.group(1)
                deps, recipe = rules.setdefault(target, ([], []))
                deps += [d for d in (hit.group(2) or "").split() if d != "|"]
            elif not line.startswith("#"):
                target = None
    return rules


class Tree:
    def __init__(self, root=ROOT):
        self.root = root
        self.files = {p.name: p for d in ("tools", "tests") for p in sorted((root / d).iterdir())
                      if p.suffix in (".py", ".sh")}
        self.rules = make_database(root)
        self.short = {}
        for target in self.rules:
            if target.endswith((".o", ".d", ".a", ".h", ".cc", ".inc", ".mk", ".json", ".txt", ".stamp")):
                continue
            name = target.rsplit("/", 1)[-1]
            if re.search(r"[-_0-9]", name):     # "unit" or "asan" in a sentence is no call of that target
                self.short.setdefault(name, set()).add(target)

    def tests(self):
        found = {}
        for path in sorted((self.root / "tests").glob("*.py")):
            if can_be_started(path.read_text(errors="replace")):
                found[path.name] = "python"
        for target, (deps, recipe) in self.rules.items():
            deps = deps + [d for made in deps if made.endswith(".cc") for d in self.rules.get(made, ((), ()))[0]]
            if re.fullmatch(r"build/[^/]+", target) and target.rsplit("/", 1)[-1] in self.short:
                if any(d.startswith("tests/") and d.endswith(".cc") for d in deps) or \
                        any(re.search(r"\btests/\S+\.cc\b", line) for line in recipe) or \
                        any(re.search(r"/tests/[^/]+\.o$", d) for d in deps):
                    found[target[6:]] = "program"
        return found

    def shell(self, path):
        return shell_words(path.read_text(errors="replace"), [*self.files, *self.short])

    def walk(self, words=(), targets=()):
        """Everything that is reached from a set of words, or from make targets."""
        reached, todo = set(), []

        def see(names):
            for name in names:
                if name in self.files:
                    todo.append(self.files[name])
                todo.extend(self.short.get(name, ()))

        see(words)
        todo.extend(targets)
        while todo:
            item = todo.pop()
            if item in reached:
                continue
            reached.add(item)
            if isinstance(item, Path):
                if item.suffix == ".py":
                    see(python_strings(item))
                elif item.name != "gate.sh":
                    see(self.shell(item))
            elif item in self.rules:
                deps, recipe = self.rules[item]
                todo.extend(d for d in deps if d in self.rules)
                see(WORD.findall(" ".join(recipe)))
        return {item.name if isinstance(item, Path) else item[6:] if item.startswith("build/") else item
                for item in reached}


def read_list(root):
    entries = []
    for number, line in enumerate((root / LIST).read_text().splitlines(), 1):
        if line.strip() and not line.startswith("#"):
            pattern, _, reason = line.partition(":")
            entries.append((number, pattern.strip(), reason.strip()))
    return entries


def problems(tests, gate, entries):
    out = []
    for name, kind in sorted(tests.items()):
        if name not in gate and not any(fnmatch.fnmatchcase(name, p) for _, p, _ in entries):
            out.append(f"{kind} {name}: neither run by the gate nor named in {LIST}")
    for number, pattern, reason in entries:
        fits = [name for name in tests if fnmatch.fnmatchcase(name, pattern)]
        if not reason:
            out.append(f"{LIST}:{number}: {pattern} has no reason")
        if not fits:
            out.append(f"{LIST}:{number}: {pattern} names no test of the tree")
        elif all(name in gate for name in fits):
            out.append(f"{LIST}:{number}: {pattern} is run by the gate")
    return out


def self_test():
    tests = {"a.py": "python", "b-unit": "program", "c-asan": "program"}
    good = [(1, "*-asan", "sanitizer")]
    cases = [
        ("in order", tests, {"a.py", "b-unit"}, good, 0),
        ("a new test", dict(tests, **{"new.py": "python"}), {"a.py", "b-unit"}, good, 1),
        ("a row that is gone", tests, {"a.py"}, good, 1),
        ("a listed test that is gone", tests, {"a.py", "b-unit"}, good + [(2, "old.py", "x")], 1),
        ("a listed test that the gate runs", tests, {"a.py", "b-unit"}, good + [(2, "a.py", "x")], 1),
        ("no reason", tests, {"a.py", "b-unit"}, [(1, "*-asan", "")], 1),
    ]
    bad = [name for name, t, g, e, want in cases if len(problems(t, g, e)) != want]
    print("FAIL " + ", ".join(bad) if bad else f"PASS self-test: {len(cases)} cases")
    return bool(bad)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--all", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    options = parser.parse_args()
    if options.self_test:
        return self_test()
    tree = Tree()
    tests = tree.tests()
    gate = tree.walk(tree.shell(ROOT / "tests/gate.sh"))
    entries = read_list(ROOT) if (ROOT / LIST).exists() else []
    if options.all:
        unit = tree.walk(targets=["unit"])
        for name, kind in sorted(tests.items()):
            who = "gate" if name in gate else "unit" if name in unit else "nobody"
            why = next((r for _, p, r in entries if fnmatch.fnmatchcase(name, p)), "") if who != "gate" else ""
            print(f"{kind}\t{who}\t{name}\t{why}")
    wrong = problems(tests, gate, entries)
    if not options.all:
        print("\n".join(wrong))
    counts = {kind: [sum(k == kind for k in tests.values()),
                     sum(k == kind and n in gate for n, k in tests.items())] for kind in ("python", "program")}
    print(("FAIL" if wrong else "PASS") + " inventory: " + ", ".join(
        f"{run} of {all_} {kind} tests run by the gate" for kind, (all_, run) in counts.items())
        + f", {len(wrong)} not accounted for", file=sys.stderr if options.all else sys.stdout)
    return bool(wrong)


if __name__ == "__main__":
    sys.exit(main())
