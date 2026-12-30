#!/usr/bin/env python3
"""Histories over which the server is killed: with the append-only file on, what it holds after a new start has to fit as well.

  crash.py --binary build/tomokv [--minutes N] [--modes strict-always,default-always,...] [--jobs N] [--cpus 0-7] [--port 28900] [--seed N] [--out DIR]

One server at a time per job. Several hunts share it, each with names of its own, and go on whatever happens to it. It is killed with
SIGKILL again and again and started on its log. Then a hunt looks at the keys of the history that was under way, and judges:
  strict order    every write that was answered is there (appendfsync always and everysec: a reply waits for the log), of those without a
                  reply a beginning of some order
  default order   with appendfsync always the same, but each write without a reply can be missing by itself
Exit 1 if a history had no legal order, or a server did not come back."""
import argparse
import itertools
import pathlib
import random
import re
import shutil
import signal
import subprocess
import sys
import threading
import time

import run

ALWAYS = ['--appendonly', 'yes', '--appendfsync', 'always']
STRICT = ['--strict-order', '1']
MODES = {
    'strict-always': ('strict', STRICT + ALWAYS),
    'default-always': ('default', ALWAYS),
    'strict-everysec': ('strict', STRICT + ['--appendonly', 'yes', '--appendfsync', 'everysec']),
    'strict-always-readlocal': ('strict', STRICT + ALWAYS + ['--read-local', '1']),
    'default-always-epoll': ('default', ALWAYS + ['--net-io', 'epoll']),
    'strict-always-epoll': ('strict', STRICT + ALWAYS + ['--net-io', 'epoll']),
    'default-always-reorder': ('default', ALWAYS + ['--reorder', '1', '--read-local', '1']),
    'strict-always-one-db': ('strict', STRICT + ALWAYS + ['--reorder', '1', '--databases', '1']),
}
# Here a reply does not wait for the log, and a kill can take writes that were answered: what the check has to find.
CONTROLS = {'control-everysec': ('default', ['--appendonly', 'yes', '--appendfsync', 'everysec'])}
FLAVOURS = [['--mix', 'string,count'], ['--mix', 'list,set,hash,zset'], ['--mix', 'string,list', '--side', 'rewrite'], ['--mix', 'string', '--hooks'],
            ['--mix', 'long,longlist'], ['--mix', 'stream,types'], ['--mix', 'string,set', '--side', 'handoff,rewrite'], ['--mix', 'string,list', '--side', 'bgsave,kill'],
            ['--mix', 'count,sort', '--side', 'rewrite'], ['--mix', 'wideset,widehash,widelist,widezset', '--side', 'rewrite'], ['--small', '--side', 'rewrite,handoff']]
# One hunt that has the server for itself, every third round: these take whole databases, or see each other's keys. A hunt that shares
# its server refuses a mix that takes whole databases, and draws none if no mix is named (--small).
ALONE = [['--mix', 'whole'], ['--mix', 'databases'], ['--mix', 'expiry'], ['--mix', 'databases', '--side', 'rewrite,handoff'], ['--mix', 'whole', '--side', 'rewrite'],
         ['--mix', 'expiry', '--side', 'rewrite'], ['--mix', 'publish']]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--minutes', type=float, default=1)
    parser.add_argument('--modes', default=','.join(MODES))
    parser.add_argument('--jobs', type=int, default=1)
    parser.add_argument('--hunts', type=int, default=4, help='hunts on one server')
    parser.add_argument('--turn', type=float, default=20)
    parser.add_argument('--cpus', default='0-7')
    parser.add_argument('--workers', type=int, default=4)
    parser.add_argument('--port', type=int, default=28900)
    parser.add_argument('--seed', type=int, default=1)
    parser.add_argument('--out', type=pathlib.Path, default=pathlib.Path('.'))
    parser.add_argument('--known', help='open defects that are no report', default=run.OPEN)
    parser.add_argument('--flavour', action='append')
    options = parser.parse_args()
    options.out = options.out.resolve()
    options.out.mkdir(parents=True, exist_ok=True)
    hunt = run.build(options.cpus)
    everything = run.cpus(options.cpus)
    modes = options.modes.split(',')
    flavours = [f.split() for f in options.flavour] if options.flavour else FLAVOURS
    end = time.monotonic() + options.minutes * 60
    totals = {mode: [0, 0, 0, 0, 0, 0] for mode in modes}  # histories, those over a kill, commands, without an order, undecided, kills
    lock, turns, failed = threading.Lock(), itertools.count(), []
    for sign in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sign, run.end_early)

    def turn(number, slot):
        mode = modes[number % len(modes)]
        rules, arguments = {**MODES, **CONTROLS}[mode]
        dice = random.Random(options.seed * 1000 + number)
        first = (number * options.workers // 2) % len(everything)
        mine = [everything[(first + i) % len(everything)] for i in range(min(options.workers, len(everything)))]
        port = options.port + slot
        directory = options.out / f'server-{mode}-{port}'
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir(parents=True)
        log = (directory / 'log').open('a')

        def start():
            server = subprocess.Popen(['taskset', '-c', ','.join(map(str, mine)), options.binary, '--save', '', '--enable-debug-command', 'yes', '--shards', '16',
                                       *arguments, '--port', str(port), '--bind', '127.0.0.1', '--dir', str(directory)], stdout=log, stderr=log)
            run.RUNNING.add(server)
            until = time.monotonic() + 60
            while time.monotonic() < until and server.poll() is None:
                if subprocess.run(['redis-cli', '-p', str(port), 'PING'], capture_output=True).stdout.startswith(b'PONG'):
                    return server
                time.sleep(.01)
            run.RUNNING.discard(server)
            server.kill()
            server.wait()
            raise RuntimeError(f'{mode}: the server does not start on its log, see {directory}')

        server = start()
        until = min(time.monotonic() + options.turn, end)
        hunts, turn_of_mode = [], number // len(modes)
        if options.flavour or turn_of_mode % 3 != 2:
            mix = [flavours[(turn_of_mode + number + i) % len(flavours)] for i in range(options.hunts)]
        else:
            mix = [[*ALONE[(turn_of_mode // 3 + number) % len(ALONE)], '--alone']]
        for i, flavour in enumerate(mix):
            command = ['taskset', '-c', options.cpus, hunt, '127.0.0.1', port, '--durable', '--names', 'abcdefghij'[i], '--rules', rules,
                       '--seconds', max(1, until - time.monotonic()), '--seed', (options.seed * 1000 + number) * 100 + i, '--out', options.out, '--no-shrink', '--keep-going',
                       *(['--known', options.known] if options.known else []), *flavour]
            hunts.append(subprocess.Popen(list(map(str, command)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True))
            run.RUNNING.add(hunts[-1])
        kills = 0
        try:
            while time.monotonic() < until and any(h.poll() is None for h in hunts):
                time.sleep(dice.choice([.05, .2, .5, 1]) * (.5 + dice.random()))
                server.kill()
                server.wait()
                run.RUNNING.discard(server)
                kills += 1
                server = start()
        except RuntimeError as problem:
            with lock:
                failed.append(mode)
                print(problem, flush=True)
            for h in hunts:
                h.kill()
            server = None
        for h in hunts:
            out, _ = h.communicate()
            run.RUNNING.discard(h)
            over = re.search(r'(\d+) of the histories met the end', out)
            said = re.search(r'(\d+) histories, (\d+) commands, (\d+) without a legal order, (\d+) undecided', out)
            with lock:
                if over and said:
                    for place, n in zip((0, 2, 3, 4), said.groups()):
                        totals[mode][place] += int(n)
                    totals[mode][1] += int(over.group(1))
                if h.returncode and server:
                    failed.append(mode)
                    name = options.out / f'failed-{mode}-{options.seed * 1000 + number}-{hunts.index(h)}.txt'
                    name.write_text(' '.join(map(str, h.args)) + '\n' + out)
                    seeds = re.findall(r'^# (seed .*)$', out, re.M)
                    print(f'{time.strftime("%H:%M:%S")} {mode}: exit {h.returncode}, {len(seeds)} reports in {name}: {seeds[0] if seeds else out[-200:]}', flush=True)
        totals[mode][5] += kills
        if server:
            run.RUNNING.discard(server)
            server.terminate()
            try:
                server.wait(30)
            except subprocess.TimeoutExpired:
                print(f'{mode}: SIGTERM does not end the server, pid {server.pid}', flush=True)
                failed.append(mode)
                server.kill()
        log.close()

    def job(slot):
        while end - time.monotonic() > 2:
            with lock:
                number = next(turns)
            turn(number, slot)

    threads = [threading.Thread(target=job, args=(slot,)) for slot in range(options.jobs)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    print(f'{"mode":26} {"histories":>10} {"over a kill":>12} {"commands":>10} {"no order":>9} {"undecided":>9} {"kills":>6}')
    for mode in modes:
        histories, over, commands, bad, undecided, kills = totals[mode]
        print(f'{mode:26} {histories:10} {over:12} {commands:10} {bad:9} {undecided:9} {kills:6}')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
