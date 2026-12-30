#!/usr/bin/env python3
"""The part of the search for wrong orders that runs in the gate, about a minute: docs/CORRECTNESS.md.

  gate.py --binary build/tomokv [--cores 0-3] [--port 28900] [--output DIR] [--only selftest,programs,random,crash,moves]

  selftest  the checker judges histories by hand as it should, agrees with trying every order, and sees faults that are put in
  programs  the small programs that once showed a defect (programs/*.txt), in the modes that each names; sorts.py, held.py, startover.py, logswitch.py
  random    histories from fixed seeds in six modes of the server
  crash     the server is killed under the histories, strict order with the append-only file
  moves     histories from fixed seeds while connections go to other workers. Only on demand: the server is built with -DTOMO_TEST_CLIENT_MOVE
Exit 1 with the reports if a history has no legal order, a reply does not come or a server goes away."""
import argparse
import concurrent.futures
import pathlib
import re
import subprocess
import sys
import tempfile
import threading
import time

import run

SEED = 20251225
RANDOM = [  # mode of the server, histories, arguments of the hunt
    ('default', 1500, []), ('strict', 1500, []), ('readlocal', 1000, ['--hooks']), ('reorder', 1000, ['--side', 'handoff,bgsave']),
    ('one-db', 400, ['--mix', 'blocklist,blockzset,blockstream']), ('strict-all', 1200, ['--hooks', '--side', 'handoff,bgsave']),
    ('strict-readlocal', 400, ['--cache', '--small', '--side', 'handoff,grow']), ('strict-epoll', 120, ['--side', 'bgsave', '--reader']),
    ('strict', 120, ['--mix', 'widelist,wideset,widehash,widezset']), ('strict-reorder', 600, ['--mix', 'databases,blockdatabases,publish', '--side', 'handoff']),
    ('default', 300, ['--mix', 'expiry']), ('strict', 300, ['--mix', 'long,longlist', '--side', 'bgsave']), ('readlocal', 300, ['--mix', 'long,longlist', '--side', 'bgsave,handoff']),
]
MOVES = [  # the same with --client-lb 1, and connections move all the time
    ('default', 1200, ['--side', 'pause,client']), ('strict', 900, ['--side', 'pause,handoff,client']), ('readlocal', 800, ['--side', 'kill,handoff,client']),
    ('reorder', 800, ['--cache', '--side', 'pause,client']), ('epoll', 600, ['--side', 'pause,bgsave,client']), ('one-db', 600, ['--mix', 'blocklist,blockzset,blockstream', '--side', 'client']),
    ('strict-all', 600, ['--side', 'pause,client']), ('strict-readlocal', 300, ['--mix', 'long,longlist', '--side', 'bgsave,client']),
]


def programs():
    """By mode: (file, runs, more arguments of the hunt). What is open is left out and counted."""
    wanted, left = {}, []
    for file in sorted((run.HERE / 'programs').glob('*.txt')):
        says = dict(re.findall(r'^# (modes|tries|open|hunt): (.*)$', file.read_text(), re.M))
        if 'open' in says:
            left.append(file.stem)
            continue
        for mode in says['modes'].split():
            wanted.setdefault(mode, []).append((file, int(says.get('tries', 2000)), says.get('hunt', '').split()))
    return wanted, left


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--cores', default='0-3')
    parser.add_argument('--port', type=int, default=28900)
    parser.add_argument('--output', type=pathlib.Path)
    parser.add_argument('--only', default='selftest,programs,random,crash')
    options = parser.parse_args()
    options.out = (options.output or pathlib.Path(tempfile.mkdtemp(prefix='history-gate-'))).resolve()
    options.out.mkdir(parents=True, exist_ok=True)
    options.binary, options.redis, options.keep_hung = str(pathlib.Path(options.binary).resolve()), None, False
    parts = options.only.split(',')
    hunt = run.build(options.cores)
    witness = run.witness(hunt, options.cores, options.out)
    bad, begin, reading = [], time.monotonic(), threading.Lock()

    def say(what, ok, detail=''):
        print(f'{time.monotonic() - begin:5.1f} s  {"ok  " if ok else "FAIL"} {what}{"  " + detail if detail else ""}', flush=True)
        if not ok:
            bad.append(what)

    def hunting(what, port, rules, arguments, limit):
        if '--reader' in arguments:  # a server on the file of each BGSAVE; there is one port for it
            at = arguments.index('--reader') + 1
            with reading:
                return hunting_(what, port, rules, [*arguments[:at], f"{options.port + 2} {options.binary} --shards 16 --save ''", *arguments[at:]], limit)
        return hunting_(what, port, rules, arguments, limit)

    def hunting_(what, port, rules, arguments, limit):
        command = ['taskset', '-c', options.cores, hunt, '127.0.0.1', port, '--rules', rules, '--out', options.out, '--known', run.OPEN, *witness, *arguments]
        since = time.monotonic()
        try:
            done = subprocess.run(list(map(str, command)), capture_output=True, text=True, timeout=limit)
        except subprocess.TimeoutExpired:
            say(what, False, f'not done after {limit} s')
            return False
        said = done.stdout + done.stderr
        lines = [line for line in said.splitlines() if re.match('ok|FAIL|#', line)]
        say(what, done.returncode == 0, f'{time.monotonic() - since:.1f} s, ' + (lines[-1 if done.returncode == 0 else 0][:150] if lines else said[-150:].strip()))
        if done.returncode:
            name = options.out / (re.sub(r'\W+', '-', what) + '.txt')
            name.write_text(' '.join(map(str, command)) + '\n' + said)
            print(f'         the report: {name}')
        return done.returncode == 0

    def on_server(slot, name, mode, work, more=()):
        rules, arguments, _ = run.MODES[mode]
        try:
            server = run.Server(options, f'{name}-{mode}', options.port + slot, options.cores, [*arguments, *more])
        except RuntimeError as problem:
            say(f'{name} {mode}', False, str(problem))
            return
        try:
            work(options.port + slot, rules)
        finally:
            server.stop()

    def replay(slot, mode, files):
        def work(port, rules):
            for file, tries, more in files:
                if not hunting(f'program {file.stem}, {mode}', port, rules, ['--replay', file, '--tries', tries, '--timeout-ms', 10000, *more], 60):
                    return  # the server can be gone, or hang
        on_server(slot, 'programs', mode, work)

    def search(slot, number, histories_of=RANDOM, more=()):
        mode, histories, arguments = histories_of[number]
        what = f'random histories, {mode}{" " + " ".join(arguments) if arguments else ""}'.removesuffix(' --reader')
        on_server(slot, f'random{number}', mode,
                  lambda port, rules: hunting(what, port, rules, ['--seconds', 40, '--histories', histories, '--seed', SEED + number, '--no-shrink', '--timeout-ms', 20000, *arguments], 90), more)

    def script(slot, mode, what, *command):
        def work(port, _):
            done = subprocess.run(['taskset', '-c', options.cores, sys.executable, '-B', run.HERE / command[0], str(port), *command[1:]], capture_output=True, text=True)
            say(f'{what}, {mode}', done.returncode == 0, (done.stdout + done.stderr)[-300 if done.returncode else 0:].strip()[:300])
        on_server(slot, command[0].removesuffix('.py'), mode, work)

    if 'selftest' in parts:
        done = subprocess.run(['taskset', '-c', options.cores, run.build(options.cores, 'selftest'), '0.05'], capture_output=True, text=True)
        say('selftest of the checker', done.returncode == 0, (done.stdout + done.stderr).strip().splitlines()[-1] if done.returncode else '')
    work = []
    if 'programs' in parts:
        by_mode, left = programs()
        if left:
            print(f'         left out, not repaired yet: {", ".join(left)}')
        work += [lambda slot, m=mode, f=files: replay(slot, m, f) for mode, files in by_mode.items()]
        work += [lambda slot: script(slot, 'default', 'SORT with BY and GET beside writers of its keys', 'sorts.py', '3')]
        for mode in ('default', 'reorder', 'one-db', 'strict', 'strict-reorder'):
            work += [lambda slot, m=mode: script(slot, m, 'a lifetime ends while a unit waits', 'held.py'), lambda slot, m=mode: script(slot, m, 'a unit starts over', 'startover.py')]
        work += [lambda slot: script(slot, 'default', 'the log goes on and off beside writes', 'logswitch.py', '8')]
    if 'random' in parts:
        work += [lambda slot, n=n: search(slot, n) for n in range(len(RANDOM))]
    if 'moves' in parts:
        work += [lambda slot, n=n: search(slot, n, MOVES, ['--client-lb', '1']) for n in range(len(MOVES))]
    # Two servers at a time share the cores: a worker that is stopped in the middle of something makes rare orders common.
    slots = [0, 1]
    with concurrent.futures.ThreadPoolExecutor(len(slots)) as pool:
        def one(item):
            slot = slots.pop()
            try:
                item(slot)
            finally:
                slots.append(slot)
        for result in [pool.submit(one, item) for item in work]:
            result.result()
    if 'crash' in parts:  # the default order comes in when it does not bring back half of a transaction any more (docs/CORRECTNESS.md)
        done = subprocess.run([sys.executable, '-B', run.HERE / 'crash.py', '--binary', options.binary, '--minutes', '0.2', '--turn', '6', '--hunts', '4', '--cpus', options.cores,
                               '--port', str(options.port), '--out', options.out / 'crash', '--seed', str(SEED), '--modes', 'strict-always,strict-everysec'], capture_output=True, text=True)
        lines = (done.stdout + done.stderr).strip().splitlines()
        say('histories over a kill, strict order', done.returncode == 0, ' | '.join(' '.join(line.split()) for line in (lines[-2:] if done.returncode == 0 else lines[:3])))
    print(f'{len(bad)} of the parts failed' if bad else f'ok: {time.monotonic() - begin:.0f} s')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
