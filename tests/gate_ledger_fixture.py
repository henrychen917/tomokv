"""Check the explicit receipt fixture against gate.sh's declared full row inventory.

This is a source inventory, never execution evidence. Only literal assignments,
finite for-lists, literal continue guards, finite label helpers, row_begin and
collect_job declarations are interpreted in Python;
no shell, server, build, workload, or run ledger is executed/read. Unsupported label
expressions fail closed. The fixture remains independently reviewed, including
duplicate occurrences. Never regenerate it from a partial gate run.
"""
from collections import Counter
import fnmatch
import json
from pathlib import Path
import re
import shlex
import sys
import unittest

from gate_history import canonical_label


ROOT = Path(__file__).resolve().parents[1]
FIXTURE = "tests/fixtures/nullrefresh-ledger-labels.json"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def expand(word, values, label_functions=None):
    call = re.fullmatch(r"\$\((\w+) (\"[^\"\n]*\"|'[^'\n]*'|[^\s();]+)\)", word)
    if call:
        require(label_functions is not None and call[1] in label_functions,
                f"unsupported gate label function: {call[1]}")
        argument = expand(shlex.split(call[2])[0], values)
        return literal_case_label(label_functions[call[1]], argument)

    def variable(match):
        substitution = re.fullmatch(r"(\w+)/([\w+-]+)/([\w+-]*)", match[1] or match[2])
        if substitution:
            name, old, new = substitution.groups()
            require(name in values and values[name] is not None,
                    f"unsupported/unbound gate label variable: {name} in {word!r}")
            return values[name].replace(old, new, 1)
        binding = re.fullmatch(r"(\w+)(?:(##|#)(.*))?", match[1] or match[2])
        require(binding is not None, f"unsupported gate label expression: {word!r}")
        name, operation, pattern = binding.groups()
        require(name in values and values[name] is not None,
                f"unsupported/unbound gate label variable: {name} in {word!r}")
        value = values[name]
        if operation:
            cuts = range(len(value) + 1)
            if operation == "##":
                cuts = reversed(cuts)
            value = next((value[i:] for i in cuts if fnmatch.fnmatchcase(value[:i], pattern)), value)
        return value

    require(not any(token in word for token in ("$(", "`", "\\")),
            f"unsupported gate label expression: {word!r}")
    result = re.sub(r"\$\{([^}]+)\}|\$(\w+)", variable, word)
    require("$" not in result, f"unsupported gate label expression: {word!r}")
    return result


def literal_case_label(source, argument):
    """Interpret a complete, echo-only case helper; never execute substitutions."""
    match = re.fullmatch(r'\s*case "\$1" in\s*\n(.*?)\s*esac\s*', source, re.S)
    require(match is not None, "unsupported gate label helper")
    labels = []
    for arm in match[1].splitlines():
        if not arm.strip():
            continue
        case = re.fullmatch(r"\s*([\w*?|+-]+)\) echo (\"[^\"\n]*\"|'[^'\n]*');;\s*", arm)
        require(case is not None, f"unsupported gate label helper arm: {arm}")
        labels.append((case[1].split("|"), case[2]))
    for patterns, label in labels:
        if any(fnmatch.fnmatchcase(argument, pattern) for pattern in patterns):
            return label[1:-1] if label.startswith("'") else expand(label[1:-1], {"1": argument})
    raise ValueError(f"missing gate label helper case: {argument}")


def continue_guard(expression):
    """Parse Bash's left-associative &&/|| lists of literal string tests."""
    lexer = shlex.shlex(expression, posix=False, punctuation_chars=";&|{}")
    lexer.whitespace_split = True
    tokens = list(lexer)
    position = 0

    def term():
        nonlocal position
        require(position < len(tokens), f"unsupported gate continue guard: {expression}")
        if tokens[position] == "{":
            position += 1
            result = chain()
            require(tokens[position:position + 2] == [";", "}"],
                    f"unsupported gate continue guard: {expression}")
            position += 2
            return result
        test = tokens[position:position + 5]
        require(len(test) == 5 and test[0] == "[" and test[4] == "]" and test[2] in ("=", "!=")
                and not any(token in test[1] + test[3] for token in ("$(", "`", "\\")),
                f"unsupported gate continue guard: {expression}")
        position += 5
        # Preserve single-quoted literals instead of treating '$name' as a binding.
        def operand(word):
            return (word.startswith("'"), shlex.split(word)[0])
        return (test[2], operand(test[1]), operand(test[3]))

    def chain():
        nonlocal position
        result = term()
        while position < len(tokens) and tokens[position] in ("&&", "||"):
            operation = tokens[position]
            position += 1
            result = (operation, result, term())
        return result

    result = chain()
    require(position == len(tokens), f"unsupported gate continue guard: {expression}")
    return result


def guard_allows(guard, values):
    operation, left, right = guard
    if operation == "&&":
        return guard_allows(left, values) and guard_allows(right, values)
    if operation == "||":
        return guard_allows(left, values) or guard_allows(right, values)
    left = left[1] if left[0] else expand(left[1], values)
    right = right[1] if right[0] else expand(right[1], values)
    equal = left == right
    return equal if operation == "=" else not equal


def statements(line):
    # Keep brace-group semicolons in a guard, as well as quoted label semicolons.
    pieces = re.split(r";(?=(?:[^\"']|\"[^\"]*\"|'[^']*')*$)", line)
    pending, depth = [], 0
    for piece in pieces:
        unquoted = re.sub(r"\"[^\"]*\"|'[^']*'", "", piece)
        depth += unquoted.count("{") - unquoted.count("}")
        pending.append(piece)
        if depth <= 0:
            yield ";".join(pending)
            pending, depth = [], 0
    if pending:
        yield ";".join(pending)


def declarations(source):
    """Project finite declarations and continue guards, discarding runtime work."""
    root, stack = [], []
    nodes = root
    for line in source.replace("\\\n", " ").splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        # Quotes protect semicolons inside labels; do/for/done may share a line.
        for piece in statements(line):
            piece = piece.strip()
            if piece.startswith("do "):
                piece = piece[3:]
            loop = re.fullmatch(r"for (\w+) in (.*)", piece)
            if loop:
                children = []
                nodes.append(("for", loop[1], loop[2], children))
                stack.append(nodes)
                nodes = children
            elif piece == "done":
                require(stack, "unmatched done in gate label declarations")
                nodes = stack.pop()
            elif re.search(r"\|\|\s*continue\b", piece):
                guard = re.fullmatch(r"(.*?)\s*\|\|\s*continue", piece)
                require(guard is not None and stack, f"unsupported gate continue guard: {piece}")
                nodes.append(("guard", continue_guard(guard[1])))
            elif re.match(r"(?:row_begin|collect_job)\s", piece):
                words = shlex.split(piece)
                require(len(words) >= 2, f"missing gate label: {piece}")
                nodes.append((words[0], words[1]))
            elif re.match(r"IFS=[-:] read -r ", piece):
                match = re.fullmatch(r'IFS=([-:]) read -r (.*?) <<< "(.*?)"', piece)
                require(match is not None, f"unsupported gate label split: {piece}")
                nodes.append(("split", match[2].split(), match[3], match[1]))
            elif re.match(r"(?:local )?\w+=\$\(", piece):
                assignment = re.fullmatch(r"(?:local )?(\w+)=(\$\(.*\))", piece)
                if assignment:
                    nodes.append(("assign", assignment[1], assignment[2]))
                else:
                    name = re.match(r"(?:local )?(\w+)=", piece)[1]
                    nodes.append(("assign", name, "$(unsupported)"))
            elif re.match(r"(?:local )?\w+=", piece):
                # Ignore irrelevant executable values. If a label uses one, expand
                # refuses its unavailable binding instead of inventing a value.
                try:
                    words = shlex.split(piece)
                except ValueError:
                    continue
                for word in words:
                    assignment = re.fullmatch(r"(\w+)=(.*)", word)
                    if assignment:
                        nodes.append(("assign", assignment[1], assignment[2]))
            elif re.search(r"\b(?:row_begin|collect_job)\s", piece):
                raise ValueError(f"unsupported gate row declaration: {piece}")
    require(not stack, "unclosed for-list in gate label declarations")
    return root


def emits(nodes):
    return any(node[0] in ("row_begin", "collect_job") or
               node[0] == "for" and emits(node[3]) for node in nodes)


def evaluate(nodes, values, collect, label_functions=None):
    labels = []
    for kind, *args in nodes:
        if kind == "for":
            name, words, children = args
            if emits(children):
                for word in shlex.split(expand(words, values)):
                    labels += evaluate(children, dict(values, **{name: word}), collect, label_functions)
        elif kind == "guard":
            if not guard_allows(args[0], values):
                return labels
        elif kind == "assign":
            try:
                values[args[0]] = expand(args[1], values, label_functions)
            except ValueError:
                values[args[0]] = None
        elif kind == "split":
            names, expression, separator = args
            parts = expand(expression, values).split(separator, len(names) - 1)
            require(len(parts) == len(names), f"gate label split changed: {expression}")
            values.update(zip(names, parts))
        elif kind == "collect_job":
            labels += collect(expand(args[0], values))
        elif kind == "row_begin":
            # This one counter is deliberately canonicalized at the declaration,
            # exactly as gate.sh canonical_label does after a real measurement.
            label = re.sub(r"suppressed=\$TLS_ZC\b", "suppressed=N", args[0])
            labels.append(canonical_label(expand(label, values, label_functions)))
    return labels


def written_out(gate):
    """Rows of one shape often share a helper that takes the label as an argument:
    `job_x(){ same_row x "what the row says" group; }`. Each counts as if it were written out."""
    helpers = {}
    for match in re.finditer(r"^(\w+)\(\)\{[^\n]*\n(.*?)^\}\n", gate, re.M | re.S):
        place = re.search(r'\blabel="\$([1-9])"', match[2])
        if place and not match[1].startswith("job_") and match[2].count("row_begin") == 1:
            require('row_begin "$label"' in match[2], f"unsupported row helper: {match[1]}")
            helpers[match[1]] = int(place[1]), match[0]
    for name, (place, text) in helpers.items():
        def row(match):
            words = shlex.split(match[2])
            require(len(words) >= place, f"{match[1]} gives {name} no label")
            return f"{match[1]}(){{\n  local label={shlex.quote(words[place - 1])}\n  row_begin \"$label\"\n}}"
        gate = re.sub(rf"^(job_\w+)\(\)\{{ {name} ([^\n]*); \}}$", row, gate, flags=re.M).replace(text, "")
    return gate


def source_labels(gate, tier="full"):
    """Successful quick/full, non-NIC inventory, preserving repeated row occurrences.

    collect_job's full source section determines reachability/multiplicity. The
    two differential folds contribute their public job_label, not private child
    rows. The headline ABBA reporting section and optional NIC are outside it.
    """
    require(tier in ("quick", "full"), f"unsupported gate inventory tier: {tier}")
    gate = written_out(gate)
    helpers = re.findall(r"^evictcap_label\(\)\{\n(.*?)^\}", gate, re.M | re.S)
    require(len(helpers) == 1, "evictcap finite label helper missing or ambiguous")
    label_functions = {"evictcap_label": helpers[0]}
    # Standalone case helpers delimit the preceding job too. In particular,
    # hang11_case is defined after job_scriptfix4 but only called by partial jobs.
    starts = list(re.finditer(r"^(candidate_identity|job_\w+|feature_\w+_job|frontrun11_case|hang11_case)\(\)\{",
                             gate, re.M))
    bodies = {match[1]: gate[match.end():starts[i + 1].start() if i + 1 < len(starts)
                            else gate.index("\n# ---- 0. preflight:", match.end())]
              for i, match in enumerate(starts)}
    batteries = re.search(r'^FEATURE_BATTERIES="([^"\n]*)"$', gate, re.M)
    require(batteries is not None, "gate FEATURE_BATTERIES declaration missing")
    global_values = {"FEATURE_BATTERIES": batteries[1]}
    dispatch = re.findall(r'^    ([\w*-]+)\) (\w+)(?: "([^"]*)")?;;$', bodies["job_body"], re.M)

    def public_label(name):
        for match in re.finditer(r"^    ([^\n]+?)\) (.*?);;", bodies["job_label"], re.M | re.S):
            if not fnmatch.fnmatchcase(name, match[1]):
                continue
            body = match[2]
            values = {"1": name}
            # job_label's eviction conversion is presentation grammar, not work.
            split = re.search(r'IFS=- read -r (.*?) <<< "\$1"', body)
            if split:
                values.update(zip(split[1].split(), name.split("-")))
                require('[ "$mode" != armed ] || mode=fused+armed' in body,
                        "eviction job_label conversion changed; review fixture inventory")
                if values["mode"] == "owner":
                    require("mode='fused owner'" in body, "missing owner label")
                    values["mode"] = "fused owner"
                if values["mode"] == "armed":
                    values["mode"] = "fused+armed"
            echoed = re.findall(r"\becho (\"[^\"]*\"|'[^']*')", body)
            require(len(echoed) == 1, f"unsupported public job_label declaration: {name}")
            return canonical_label(expand(shlex.split(echoed[0])[0], values))
        raise ValueError(f"missing public job_label declaration: {name}")

    def collect(name):
        if name == 'rootcompat':
            # The default worker recursively invokes its nine named cases.
            # Read that finite list from the source, preserving one public
            # row per invocation rather than inventing a "rootcompat" case.
            body = bodies['job_rootcompat']
            group = re.search(r'if \[ "\$1" = all \]; then\s+'
                              r'local rootcompat_tmp=\$TMPDIR case\s+'
                              r'for case in ([^;]+); do\s+'
                              r'TMPDIR="\$rootcompat_tmp/\$case"; mkdir -p "\$TMPDIR"\s+'
                              r'job_rootcompat "\$case"\s+done\s+'
                              r'TMPDIR=\$rootcompat_tmp\s+return\s+fi', body)
            require(group is not None, 'rootcompat finite worker declaration changed')
            return [label for case in shlex.split(group[1])
                    for label in collect('rootcompat-' + case)]
        if name in ("differ-owner", "differ-armed") or name.startswith("evict-"):
            return [public_label(name)]
        function, argument = "job_" + name, name
        for pattern, target, expression in dispatch:
            if fnmatch.fnmatchcase(name, pattern):
                function, argument = target, expand(expression, {"name": name})
                break
        require(function in bodies, f"unknown collected gate job: {name}")
        body = bodies[function]
        if function == "job_feature_cell":
            cell = argument.removeprefix("feature-cell-")
            require('row_begin "$label"' in body and 'local label="feature $FEATURE_CELL"' in body,
                    "feature declaration missing")
            if cell == 'fused-home-max-nopin':
                return ['feature ' + cell]
            require(re.fullmatch(r'1s-[01]-[01]-[01]-[01]', cell), "unknown fused product")
            require('IFS=- read -r m r c q action <<< "$FEATURE_CELL"' in body and
                    """[ "$action" = 0 ] && action=boot || action='reject obsolete controller option'""" in body,
                    "feature action declaration changed")
            _, r, c, q, action = cell.split('-')
            template, = re.findall(r'^[ ]*label="(feature fused [^"]+)"', body, re.M)
            return [expand(template, dict(r=r, c=c, q=q, action=(
                'boot' if action == '0' else 'reject obsolete controller option')))]
        if function.startswith("job_hang11_"):
            call = re.fullmatch(r"\s*hang11_case (\w+); \}\s*", body)
            require(call is not None, "hang11 finite worker declaration changed")
            return evaluate(declarations(bodies["hang11_case"]),
                            dict(global_values, **{"1": call[1]}), collect, label_functions)
        if function == "job_txnfix4":
            labels = dict(re.findall(r"^    (\w+)\) label='([^'\n]+)';;", body, re.M))
            require(set(labels) == {"oom", "watch", "crash", "hash", "placement"},
                    "txnfix4 finite label declaration changed")
            require(argument in labels, "unknown txnfix4 case")
            return evaluate(declarations(body),
                            dict(global_values, **{"1": argument, "label": labels[argument]}), collect, label_functions)
        if function == "job_iowake":
            # Same literal case map as job_txnfix4: one public row per case, its label verbatim.
            labels = dict(re.findall(r"^    (\w+)\) label='([^'\n]+)';;", body, re.M))
            require(set(labels) == {"tls", "aof", "bgsave", "loadaof"},
                    "iowake finite label declaration changed")
            require(argument in labels, "unknown iowake case")
            return evaluate(declarations(body),
                            dict(global_values, **{"1": argument, "label": labels[argument]}), collect, label_functions)
        if function == "job_parkwake_live":
            # The literal case map binds the title; the body's own split and its
            # label="parkwake $label ($mode, $engine)" assignment complete the row label.
            labels = dict(re.findall(r"^    (\w+)\) label='([^'\n]+)';;", body, re.M))
            require(set(labels) == {"retry", "script", "watchdog", "control", "epoch", "slotless"},
                    "parkwake finite label declaration changed")
            parts = argument.split("-")
            require(len(parts) == 4 and parts[0] == "parkwake" and parts[1] in labels,
                    "unknown parkwake case")
            return evaluate(declarations(body),
                            dict(global_values, **{"1": argument, "label": labels[parts[1]]}), collect, label_functions)
        if function == "job_release":
            # Source-build and external-candidate arms emit the SAME single row.
            pair = re.search(r'row_begin ("[^"\n]+")\n.*?\nelse\n  row_begin \1 external-candidate',
                             body, re.S)
            require(pair is not None, "release alternative row declaration changed")
            body = body.replace("row_begin " + pair[1] + " external-candidate", ":", 1)
        return evaluate(declarations(body), dict(global_values, **{"1": argument}), collect, label_functions)

    first = gate.index("\nstart_workers\n")
    quick = gate.index('\nif [ "$TIER" = quick ]; then', first)
    require('program_state "$EXPECT_QUICK"' in gate[quick:gate.index("\nfi", quick)],
            "quick gate inventory boundary changed")
    last = quick if tier == "quick" else gate.index("\n# Every worker has reaped", quick)
    require('candidate_identity' in gate[quick:gate.index("\nfi", quick)] and
            'candidate_identity\nphase end\nprogram_state "$((EXPECT_FULL+NIC_CHECKED))"' in gate,
            "candidate guard must precede both final tallies")
    return (evaluate(declarations(gate[first:last]), dict(global_values), collect, label_functions) +
            evaluate(declarations(bodies['candidate_identity']), dict(global_values), collect, label_functions))


def check(gate, labels):
    quick = re.findall(r"^EXPECT_QUICK=([0-9]+)\b", gate, re.M)
    require(len(quick) == 1 and int(quick[0]) > 0, "quick gate count missing or invalid")
    matches = re.findall(r"^EXPECT_FULL=([0-9]+)\b", gate, re.M)
    require(len(matches) == 1 and int(matches[0]) > 0, "full gate count missing or invalid")
    require(isinstance(labels, list) and all(isinstance(label, str) and label for label in labels),
            f"{FIXTURE}: labels must be a nonempty-string list")
    expected = source_labels(gate)
    quick_count = len(source_labels(gate, "quick"))
    missing = Counter(expected) - Counter(labels)
    extra = Counter(labels) - Counter(expected)
    def names(counter):
        return "; ".join(f"{label!r} (x{count})" for label, count in sorted(counter.items())) or "none"
    require(not missing and not extra and len(labels) == len(expected) == int(matches[0])
            and quick_count == int(quick[0]),
            f"{FIXTURE}: EXPECT_FULL={matches[0]}, fixture={len(labels)}, source declarations={len(expected)}\n"
            f"EXPECT_QUICK={quick[0]}, quick source declarations={quick_count}\n"
            f"Missing fixture labels: {names(missing)}\nExtra fixture labels: {names(extra)}\n"
            "Review the gate row additions/removals and update the explicit fixture, preserving duplicate "
            "occurrences. EXPECT_QUICK/EXPECT_FULL are maintainer-owned; do not change them to hide this "
            "failure. A run ledger, including a partial run, is never this check's source of truth.")
    return labels


def validate_fixture(root):
    return check((root / "tests/gate.sh").read_text(), json.loads((root / FIXTURE).read_text())["labels"])


class DeclarationControls(unittest.TestCase):
    def test_continue_guards_match_bash_and_only_skip_the_innermost_iteration(self):
        import subprocess
        source = r"""
for mode in 1s 2s; do
  for lane in 0 1; do
    [ "$mode" != 2s ] || [ "$lane" = 0 ] || continue
    row_begin "simple $mode $lane"
  done
  for lane in 0 1; do for reorder in 0 1; do
    row_begin "before; $mode $lane $reorder"
    [ "$mode" != 2s ] || { [ "$lane" = 0 ] && [ "$reorder" = 0 ]; } || continue
    row_begin "grouped $mode $lane $reorder"
  done; done
  for value in 0 1; do
    [ '$value' = 1 ] || continue
    row_begin "unreachable single-quoted guard"
  done
  row_begin "after $mode"
done
# && and || have the same precedence in Bash.
for value in 0 1; do
  [ "$value" = 0 ] || [ "$value" = 1 ] && [ "$value" != 0 ] || continue
  collect_job "job-$value"
done
"""
        expected = subprocess.run(['bash', '-uc',
            'row_begin(){ printf "%s\\n" "$1"; }; collect_job(){ row_begin "$1"; };\n' + source],
            text=True, capture_output=True, check=True).stdout.splitlines()
        actual = evaluate(declarations(source), {}, lambda name: [name])
        self.assertEqual(actual, expected)
        self.assertEqual(sum(label.startswith('simple ') for label in actual), 3)
        self.assertEqual(sum(label.startswith('grouped ') for label in actual), 5)
        self.assertIn('before; 2s 1 1', actual)
        self.assertEqual(actual[-2:], ['after 2s', 'job-1'])
        unguarded = '\n'.join(line for line in source.splitlines() if '|| continue' not in line)
        self.assertNotEqual(evaluate(declarations(unguarded), {}, lambda name: [name]), actual)

    def test_unsupported_continue_guards_fail_closed(self):
        for guard in ('[ "$mode" -eq 1 ] || continue',
                      'test "$mode" = 1 || continue',
                      '[ "$mode" = 1 ] || continue 2',
                      '[ "$(exit 77)" = 1 ] || continue',
                      '[ "$mode" = 1 ] || { [ "$mode" != 0 ]; echo yes; } || continue'):
            source = f'for mode in 0 1; do\n{guard}\nrow_begin "$mode"\ndone'
            with self.subTest(guard=guard), self.assertRaisesRegex(ValueError, 'unsupported gate continue guard'):
                evaluate(declarations(source), {}, lambda name: [name])
        with self.assertRaisesRegex(ValueError, 'unbound'):
            evaluate(declarations('for mode in 1; do\n[ "$missing" = 1 ] || continue\n'
                                  'row_begin "$mode"\ndone'), {}, lambda name: [name])

    def test_computed_labels_use_only_the_finite_echo_helper(self):
        from unittest import mock
        helper = r"""
case "$1" in
  split|fused|armed) echo "capacity (${1/armed/fused+armed})";;
  paths) echo 'layout; every path';;
esac
"""
        source = r"""
for part in split fused armed paths; do
  label=$(caption "$part")
  row_begin "$label"
done
"""
        with mock.patch('subprocess.run', side_effect=AssertionError('inventory cannot run a helper')):
            actual = evaluate(declarations(source), {}, lambda name: [name], {'caption': helper})
        self.assertEqual(actual, ['capacity (split)', 'capacity (fused)',
                                  'capacity (fused+armed)', 'layout; every path'])
        self.assertEqual(expand('$(caption "paths")', {},
            {'caption': helper.replace("'layout; every path'", "'literal $1'")}), 'literal $1')
        with self.assertRaisesRegex(ValueError, 'unbound'):
            evaluate(declarations(source), {}, lambda name: [name])

    def test_a_row_helper_that_takes_its_label_counts_once_per_job(self):
        gate = ('same_row(){  # job, label, groups\n  local job="$1" label="$2"; shift 2\n  row_begin "$label"\n}\n'
                'job_a(){ same_row a "one, two" x; }\njob_b(){ same_row b "it\'s" ; }\n')
        text = written_out(gate)
        self.assertNotIn("same_row", text)
        self.assertEqual([shlex.split(x)[0] for x in re.findall(r"local label=(.*)", text)], ["one, two", "it's"])
        self.assertEqual(text.count("row_begin"), 2)
        with self.assertRaises(ValueError):
            written_out(gate + "job_c(){ same_row c; }\n")

    def test_unknown_or_executable_label_helpers_fail_closed(self):
        valid = 'case "$1" in\n  known) echo "label $1";;\nesac'
        for helper in (valid.replace('echo "label $1"', 'echo "$(exit 77)"'),
                       valid.replace('echo "label $1"', 'echo "label"; exit 77'),
                       valid.replace('echo "label $1"', 'echo "label" | cat'),
                       valid + '\necho extra'):
            with self.subTest(helper=helper), self.assertRaisesRegex(ValueError, 'unsupported'):
                expand('$(caption "known")', {}, {'caption': helper})
        with self.assertRaisesRegex(ValueError, 'missing gate label helper case'):
            expand('$(caption "unknown")', {}, {'caption': valid})
        with self.assertRaisesRegex(ValueError, 'unsupported gate label function'):
            expand('$(unreviewed "known")', {}, {'caption': valid})


class FixtureControls(unittest.TestCase):
    def setUp(self):
        self.gate = (ROOT / "tests/gate.sh").read_text()
        self.labels = json.loads((ROOT / FIXTURE).read_text())["labels"]

    def test_current_inventory_and_duplicate_occurrences(self):
        self.assertEqual(check(self.gate, self.labels), self.labels)
        self.assertGreater(Counter(self.labels)["AOF writer fired (records=N)"], 1)

    def test_quick_boundary_and_count_cannot_drift(self):
        quick = source_labels(self.gate, "quick")
        full = source_labels(self.gate)
        # The candidate guard closes each tier after its last correctness job.
        # Every preceding quick row remains the exact prefix of the full tier.
        self.assertEqual(full[:len(quick) - 1], quick[:-1])
        # The logs are searched when no server of these jobs runs any more.
        self.assertEqual(quick[-3:], ["tailgen client-lb outstanding bound",
                                      "no accounting error in the log of any server",
                                      "candidate image unchanged during gate"])
        self.assertEqual(full[-1], quick[-1])
        # After globcase the full tier also runs six unit groups and three live suites.
        extra = full[len(quick) - 1:-1]
        self.assertEqual(len(extra), 17 + 6 + 3)
        self.assertEqual([row.split()[0] for row in extra[17:]],
                         ["units:"] * 6 + ["balancer:", "connections", "keyspace"])
        mutated = re.sub(r"^EXPECT_QUICK=\d+", f"EXPECT_QUICK={len(quick) + 1}", self.gate, flags=re.M)
        with self.assertRaisesRegex(ValueError, "quick source declarations="):
            check(mutated, self.labels)

    def test_partial_helper_is_not_executed_by_the_preceding_job(self):
        import os
        import subprocess
        import tempfile
        source = self.gate[self.gate.index("job_scriptfix4(){"):
                           self.gate.index("job_wave14_functions(){")]
        with tempfile.TemporaryDirectory() as directory:
            script = ('row_begin(){ printf "%s\\n" "$1"; }; py(){ :; }; '
                      'ok(){ :; }; bad(){ return 1; }; stop(){ :; };\n' + source +
                      '\nfor case in cap tracking blocked shutdown dirty; do job_scriptfix4 "$case"; done')
            actual = subprocess.run(['bash', '-ec', script], text=True, capture_output=True,
                                    check=True, env=dict(os.environ, TMPDIR=directory)).stdout.splitlines()
        labels = source_labels(self.gate)
        self.assertEqual(actual, [f'scriptfix4 {case} (1s, {engine})'
                                  for case in ('cap', 'tracking', 'blocked', 'shutdown', 'dirty')
                                  for engine in ('uring', 'epoll')])
        self.assertEqual([label for label in labels if label.startswith('scriptfix4 ')], actual)
        self.assertFalse(any(label.startswith('hang11 ') for label in labels))
        old = 'label="hang11 $case ($mode)"'
        self.assertEqual(self.gate.count(old), 1)
        self.assertEqual(source_labels(self.gate.replace(old, 'label="$(exit 77)"')), labels)

    def test_collecting_a_partial_helper_adds_its_rows_and_fails_the_fixture(self):
        boundary = '\nif [ "$TIER" = quick ]; then'
        changed = self.gate.replace(boundary, '\ncollect_job hang11_loadtimeout' + boundary)
        for tier in ('quick', 'full'):
            expected = source_labels(self.gate, tier)
            actual = source_labels(changed, tier)
            self.assertEqual(Counter(actual), Counter(expected) + Counter(['hang11 loadtimeout (1s)']))
        with self.assertRaisesRegex(ValueError, "Missing fixture labels: 'hang11 loadtimeout"):
            check(changed, self.labels)

    def test_wrong_strict_guard_loses_fused_rows_in_both_tiers(self):
        # Removing the guard is inert on a fused-only grid. Invert its mode
        # test in the collection loop so only RL=0, RO=0 survives.
        prefix, boundary, collection = self.gate.partition('\nstart_workers\n')
        guard = '[ "$SO_MODE" = 1s ] ||'
        self.assertEqual(collection.count(guard), 1)
        changed = prefix + boundary + collection.replace(guard, '[ "$SO_MODE" != 1s ] ||')
        lost = Counter(f'strict session order 1s-rl{rl}-ro{ro}-at{at}-{net}: probes or required boot refusal'
                       for rl, ro in ((0, 1), (1, 0), (1, 1))
                       for at in (0, 1) for net in ('uring', 'epoll'))
        for tier in ('quick', 'full'):
            with self.subTest(tier=tier):
                self.assertEqual(Counter(source_labels(changed, tier)) + lost,
                                 Counter(source_labels(self.gate, tier)))
        with self.assertRaisesRegex(ValueError, "Extra fixture labels: 'strict session order 1s-rl0-ro1"):
            check(changed, self.labels)

    def test_computed_helper_changes_cannot_hide_behind_the_fixture(self):
        old = "echo 'eviction capacity battery (fused, 64 shards)'"
        self.assertEqual(self.gate.count(old), 1)
        changed = self.gate.replace(old, "echo 'changed capacity label'")
        with self.assertRaisesRegex(ValueError, "Missing fixture labels: 'changed capacity label'"):
            check(changed, self.labels)

    def test_json_plan_counts_source_rows_independently_of_expect(self):
        import contextlib
        import io
        import tempfile
        from unittest import mock
        import gateplan

        (ROOT / "build/ledger11").mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / "build/ledger11") as directory:
            root = Path(directory)
            (root / 'tests').mkdir()
            (root / 'tests/gate.sh').write_text(re.sub(r'^EXPECT_(QUICK|FULL)=\d+',
                r'EXPECT_\1=1', self.gate, flags=re.M))
            output = io.StringIO()
            with mock.patch.object(gateplan, 'ROOT', root), \
                 mock.patch.object(gateplan, 'make_plan', return_value={}), \
                 mock.patch.object(sys, 'argv', ['gateplan.py', '--json']), \
                 contextlib.redirect_stdout(output):
                self.assertEqual(gateplan.main(), 0)
            inventory = json.loads(output.getvalue())['row_inventory']
            self.assertEqual(inventory['quick'], len(source_labels(self.gate, 'quick')))
            self.assertEqual(inventory['full'], len(source_labels(self.gate)))
            self.assertIn('excludes NIC', inventory['scope'])

    def test_flush_declared_product_preserves_every_actual_leg(self):
        expected = []
        for databases in (16, 1):
            for case in ('flush-pair', 'flush-script', 'flush-only'):
                expected.append(f'flushfix2 {case} FLUSHALL SYNC (databases {databases})')
            for command in ('FLUSHALL', 'FLUSHDB'):
                for mode in ('SYNC', 'ASYNC'):
                    expected.append(f'flushfix2 namespace {command} {mode} (databases {databases})')
        actual = [label for label in source_labels(self.gate) if label.startswith('flushfix2 ')]
        self.assertEqual(Counter(actual), Counter(expected))
        self.assertEqual(len(actual), 14)

    def test_stale_fixture_names_both_missing_labels(self):
        missing = [f"exbatch {group} unit + negative controls" for group in ("publication", "watch")]
        with self.assertRaises(ValueError) as error:
            check(self.gate, [label for label in self.labels if label not in missing])
        for label in missing:
            self.assertIn(repr(label) + " (x1)", str(error.exception))
        self.assertIn("Extra fixture labels: none", str(error.exception))

    def test_future_literal_row_names_missing_label(self):
        gate = self.gate.replace('job_exbatch_units(){', 'job_exbatch_units(){\n  row_begin "new literal witness"')
        with self.assertRaisesRegex(ValueError, "Missing fixture labels: 'new literal witness' "):
            check(gate, self.labels)

    def test_future_loop_row_names_missing_label(self):
        gate = self.gate.replace("for group in publication watch metadata;", "for group in publication watch metadata new-group;")
        with self.assertRaisesRegex(ValueError, "Missing fixture labels: 'exbatch new-group unit"):
            check(gate, self.labels)

    def test_retired_row_names_extra_label(self):
        gate = self.gate.replace("for group in publication watch metadata;", "for group in publication metadata;")
        with self.assertRaisesRegex(ValueError, "Extra fixture labels: 'exbatch watch unit"):
            check(gate, self.labels)

    def test_same_count_substitution_and_duplicate_loss_are_rejected(self):
        for label in (self.labels[0], "AOF writer fired (records=N)"):
            labels = self.labels.copy()
            labels.remove(label)
            labels.append("fabricated replacement")
            with self.subTest(label=label), self.assertRaises(ValueError) as error:
                check(self.gate, labels)
            self.assertIn(repr(label) + " (x1)", str(error.exception))
            self.assertIn("Extra fixture labels: 'fabricated replacement' (x1)", str(error.exception))

    def test_count_only_drift_is_actionable(self):
        gate = re.sub(r"^EXPECT_FULL=\d+", f"EXPECT_FULL={len(self.labels) + 1}", self.gate, flags=re.M)
        with self.assertRaisesRegex(ValueError, "EXPECT_QUICK/EXPECT_FULL are maintainer-owned"):
            check(gate, self.labels)

    def test_partial_fixture_cannot_redefine_inventory_via_count(self):
        gate = re.sub(r"^EXPECT_FULL=\d+", "EXPECT_FULL=1", self.gate, flags=re.M)
        with self.assertRaisesRegex(ValueError, "source declarations="):
            check(gate, self.labels[:1])

    def test_unsupported_label_expression_refuses_without_evaluation(self):
        for expression in ("$UNBOUND_LABEL", "$(exit 77)", "`exit 77`"):
            gate = self.gate.replace('job_exbatch_units(){', f'job_exbatch_units(){{\n  row_begin "{expression}"')
            with self.subTest(expression=expression), self.assertRaisesRegex(ValueError, "unsupported"):
                check(gate, self.labels)

    def test_wake_lane_case_maps_stay_finite_and_literal(self):
        parkwake = "    slotless) label='slot-less completion notices beyond a full channel';;"
        iowake = "    loadaof) label='iowake F13 DEBUG LOADAOF on the AOF writer thread (both modes, both engines)';;"
        composed = 'label="parkwake $label ($mode, $engine)"'
        for old, new, message in (
                (parkwake, parkwake + "\n    extra) label='undeclared case';;",
                 "parkwake finite label declaration changed"),
                (iowake, iowake.replace("    loadaof)", "    reload)"), "iowake finite label declaration changed"),
                (composed, 'label="parkwake $(echo extra) ($mode, $engine)"', "unsupported")):
            self.assertEqual(self.gate.count(old), 1, old)
            with self.subTest(change=new), self.assertRaisesRegex(ValueError, message):
                source_labels(self.gate.replace(old, new))

    def test_receipt_refuses_once_before_control_setup(self):
        import contextlib
        import io
        import tempfile
        from unittest import mock
        import gate_receipt as receipt

        with tempfile.TemporaryDirectory(prefix="ledger-fixture-", dir=ROOT / "build") as directory:
            root = Path(directory)
            (root / "tests/fixtures").mkdir(parents=True)
            (root / "tests/gate.sh").write_text(self.gate)
            (root / FIXTURE).write_text(json.dumps({"labels": self.labels[:-2]}))
            diagnostic = io.StringIO()
            with mock.patch.object(receipt, "ROOT", root), contextlib.redirect_stderr(diagnostic), \
                 mock.patch.object(receipt, "git", side_effect=AssertionError("control setup must not run")):
                self.assertEqual(receipt.self_test(), 1)
            output = diagnostic.getvalue()
            self.assertEqual(output.count("RECEIPT FIXTURE REFUSED:"), 1, output)
            self.assertIn("Missing fixture labels:", output)
            self.assertNotIn("setUp", output)


def self_test():
    suite = unittest.TestSuite(unittest.defaultTestLoader.loadTestsFromTestCase(case)
                               for case in (DeclarationControls, FixtureControls))
    return 0 if unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful() else 1


if __name__ == "__main__":
    try:
        if sys.argv[1:] == ["--self-test"]:
            raise SystemExit(self_test())
        require(not sys.argv[1:], "usage: gate_ledger_fixture.py [--self-test]")
        print(f"Receipt label fixture: {len(validate_fixture(ROOT))} source-declared rows agree")
    except (ValueError, OSError, KeyError) as error:
        print(f"RECEIPT FIXTURE REFUSED: {error}", file=sys.stderr)
        raise SystemExit(1)
