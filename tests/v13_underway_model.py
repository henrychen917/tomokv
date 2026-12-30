#!/usr/bin/env python3
"""Every order of steps of the count of what a worker has under way, on the code of src/core/pass_requests.h,
and then once more with each rule taken out: every one of those has to break (docs/design/worker-scheduling.md). The places
that carry the count elsewhere are looked up in the source."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
PASS, WB, LOOP = 'src/core/pass_requests.h', 'src/net/wb.h', 'src/core/io_loop.h'
RULES = [   # name, then pairs: text of the rule, what stands there without it
    ('the count bounds the turns', 'return under_way < most_under_way;', 'return true;'),
    ('but not when the disk answers', 'allowance && !disk_answers ?', 'allowance ?'),
    ('there is more room where the owners are far', 'uint64_t{std::max(allowance, bound)} * price', 'std::max(allowance, bound)'),
    ('and where a bound of its own is given', 'std::max(allowance, bound)', 'allowance'),
    ('but not for commands over several owners', 'price == 1 || one_owner(op) ? names : names * price', 'names'),
    ('and the pass beside a script knows it', 'nested.price = saved->price;', ''),
    ('the allowance bounds what one pass adds', 'return !fresh || !full();', 'return true;'),
    ('the first turn does not ask how much the pass has added', 'return !fresh || !full();', 'return !full();'),
    ('who waits for an event does not count', 'if (c.blocked()) return forget(c);', ''),
    ('an answer takes its part along', 'its -= theirs;\n        under_way -= theirs;', ''),
    ('both counts change together', 'under_way -= theirs;', ''),
    ('who goes is taken off', 'under_way -= std::exchange(part(c), 0);', 'part(c) = 0;'),
    ('no standstill before twice the length of a pass', 'if (pass_ns < standstill_ns()) return false;', ''),
    ('the time begins when there is no room', 'if (room()) wanted_ns = 0;\n        else if (', 'if (!room() && '),
    ('and anew with each answer', 'if (std::exchange(answers, false)) {', 'if (answers) wanted_ns = pass_ns;\n        if (std::exchange(answers, false)) {\n            const auto wanted_ns_ = wanted_ns; struct Back { uint64_t& to, from; ~Back() { to = from; } } back{wanted_ns, wanted_ns_};'),
    ('what hangs does not count any longer', 'under_way = wanted_ns = 0;', 'wanted_ns = 0;'),
    ('nor do the parts that were counted before', 'if (c.under_way_since() != standstills) {', 'if (false) {'),
    ('one long pass counts twice at most', 'most ? std::min(took, rounds::add(most, most)) : took', 'took'),
    ('sleep is no part of a pass', 'const uint64_t awake = now - slept;', 'const uint64_t awake = now;'),
    ('the pass beside a script goes on counting', 'nested.under_way = saved->under_way;', ''),
    ('and hands its count back', 'saved->under_way = nested.under_way;', ''),
    ('with the standstills', 'saved->standstills = nested.standstills;', ''),
    ('and its answers', 'saved->answers |= nested.answers;', ''),
]


def run(changes):
    with tempfile.TemporaryDirectory() as d:
        tree = Path(d)
        shutil.copytree(ROOT / 'src', tree / 'src', ignore=lambda at, names: [n for n in names if not (Path(at) / n).is_dir() and not n.endswith(('.h', '.inc'))])
        (tree / 'tests').mkdir()
        shutil.copy(ROOT / 'tests/v13_underway_model.cc', tree / 'tests')
        text = (tree / PASS).read_text()
        for old, new in zip(changes[::2], changes[1::2]):
            assert text.count(old) == 1, f'the rule is not in {PASS} as it is written here: {old}'
            text = text.replace(old, new)
        (tree / PASS).write_text(text)
        subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++20', '-O2', '-w', '-I.', 'tests/v13_underway_model.cc', '-o', 'model'], cwd=tree, check=True)
        done = subprocess.run(['./model'], cwd=tree, capture_output=True, text=True)
    return done.returncode, (done.stdout.strip() or f'died of signal {-done.returncode}').splitlines()[-1]


def main():
    failures = 0
    wb, loop = (ROOT / WB).read_text(), (ROOT / LOOP).read_text()
    # What the loop does for the rule: every place that takes commands out of a connection's window tells the
    # count, and every one that takes a connection from the worker does. It tells the time, and minds it asleep.
    drains = len(re.findall(r'const uint32_t retired = ', wb))
    told = len(re.findall(r'pass_answered\(c, retired\);', wb))
    writeback = (ROOT / 'src/core/wblat.h').read_text()
    for claim, holds in ((f'{drains} places take commands out, {told} of them tell', drains == told == 2),
                         ('a final waiting EXEC leaves the allowance with or without a prefix',
                          'if (state == OpState::Waits) waiting_exec(c);' in writeback and
                          'if (state == OpState::Waits && end - hole == 1) waiting_exec(c);' in writeback and
                          'if (c.barrier_held_by(BarrierOwner::Exec) && pass_requests_local) '
                          'pass_requests_local->forget(c);' in ' '.join(writeback.split())),
                         ('a connection that closes or moves is taken off',
                          'if (pass_requests_local) pass_requests_local->forget(c);' in loop and loop.count('wb_group_detach(*') == 2),
                         ('every pass tells the time, and whether the disk answers',
                          'request_window.state->at(pass_ns, sig.idle_ns, srv_->aof().syncs_replies());' in loop),
                         ('the line keeps the worker awake if it can have a turn',
                          'return turns_.size() && (!pass_requests_local || pass_requests_local->room());' in loop and
                          'receive_work_pending_ || turn_ready() ||' in loop),
                         ('else the time of the standstill ends its sleep',
                          'if (turns_.size() && pass_requests_local) deadline = std::min(deadline, '
                          'std::max(stamp, pass_requests_local->standstill_ns()));' in " ".join(loop.split()))):
        print(('ok: ' if holds else 'FAILED: ') + claim)
        failures += not holds
    names, changes = zip(*((name, rest) for name, *rest in [('the rules',), *RULES]))
    with ThreadPoolExecutor(min(8, len(os.sched_getaffinity(0)))) as pool:
        for n, (name, (code, line)) in enumerate(zip(names, pool.map(run, changes))):
            print(f'without "{name}": {line}' if n else f'{name}: {line}', flush=True)
            failures += code == 0 if n else code != 0
    print(f'v13_underway_model: {failures} failed checks')
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
