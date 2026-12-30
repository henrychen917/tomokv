#!/usr/bin/env python3
"""Random histories of concurrent commands, each checked against the guarantees of the server's order: docs/CORRECTNESS.md.

  run.py --binary build/tomokv [--minutes N] [--modes strict,default,...] [--jobs N] [--cpus 0-7] [--port 28900] [--seed N] [--out DIR]
  run.py --redis /path/to/redis-server ...      the oracle: Redis has to pass as fully ordered

Starts the servers itself. Several run at once on overlapping CPUs, so that workers are stopped in between: rare orders become
common that way. A turn of one server lasts --turn seconds; then another mode has the CPUs. Exit 1 if a history had no legal
order or a reply did not come; the programs, the histories and the smallest programs that still fail are in --out."""
import argparse
import collections
import ctypes
import itertools
import os
import pathlib
import re
import shutil
import signal
import subprocess
import sys
import threading
import time

HERE = pathlib.Path(__file__).resolve().parent
MODES = {  # name: (rules, arguments of the server, arguments of the hunt)
    'default': ('default', [], []),
    'strict': ('strict', ['--strict-order', '1'], []),
    'readlocal': ('default', ['--read-local', '1'], []),
    'reorder': ('default', ['--reorder', '1'], []),
    'one-db': ('default', ['--databases', '1'], []),
    'epoll': ('default', ['--net-io', 'epoll'], []),
    'readlocal-reorder': ('default', ['--read-local', '1', '--reorder', '1'], []),
    'strict-readlocal': ('strict', ['--strict-order', '1', '--read-local', '1'], []),
    'strict-reorder': ('strict', ['--strict-order', '1', '--reorder', '1'], []),
    'strict-one-db': ('strict', ['--strict-order', '1', '--databases', '1'], []),
    'strict-epoll': ('strict', ['--strict-order', '1', '--net-io', 'epoll'], []),
    'strict-all': ('strict', ['--strict-order', '1', '--net-io', 'epoll', '--read-local', '1', '--reorder', '1', '--databases', '1'], []),
    'atomic-0': ('default', ['--atomic', '0'], ['--single']),
    # A record holds the whole value of its key, so long lists write more than the disk takes: no limit there but that of a reply.
    'log': ('default', ['--appendonly', 'yes', '--appendfsync', 'everysec'], ['--stall-ms', '60000']),
    'strict-log': ('strict', ['--strict-order', '1', '--appendonly', 'yes', '--appendfsync', 'always'], ['--stall-ms', '60000']),
}

def mode_of(name):
    """A mode, or several of them together: one-db+readlocal+reorder."""
    parts = [MODES[n] for n in name.split('+')]
    return 'strict' if any(p[0] == 'strict' for p in parts) else 'default', [a for p in parts for a in p[1]], [a for p in parts for a in p[2]]


# Defects that are known and not repaired yet, exactly described in checker.h and lag.h: what only they explain is no report. With a
# repair its name goes from here, and the line "# open:" from the programs that show it (programs/).
OPEN = 'own-splits,old-instant,sources'

# What else happens in a turn: the server's delay hooks, moves of shards, saves, tables that grow, clients that cache what they read.
BLOCKING = ['--mix', 'blocklist,blockzset,blockstream']
FLAVOURS = [[], ['--hooks'], ['--side', 'handoff,bgsave'], BLOCKING, ['--mix', 'expiry'], ['--side', 'kill,handoff'],
            ['--mix', 'long,longlist'], ['--hooks', '--side', 'handoff'], ['--side', 'oom,pause'],
            BLOCKING + ['--hooks', '--side', 'handoff,bgsave'], ['--mix', 'stream'], ['--mix', 'long,longlist', '--hooks', '--side', 'handoff,bgsave'],
            ['--mix', 'expiry', '--hooks', '--side', 'handoff,bgsave'], ['--side', 'log,handoff'], ['--hooks', '--side', 'kill'],
            ['--mix', 'string', '--kinds', 'eval,eval', '--hooks'], ['--mix', 'long,longlist', '--big', '--side', 'handoff,bgsave'],
            ['--hooks', '--side', 'oom'], ['--mix', 'long,longlist', '--side', 'rewrite,bgsave,handoff'], ['--mix', 'set,zset', '--side', 'bgsave,handoff'],
            ['--mix', 'databases,blockdatabases'], ['--mix', 'databases,blockdatabases', '--hooks', '--side', 'handoff,bgsave'], ['--mix', 'publish', '--hooks', '--side', 'handoff'],
            ['--mix', 'widelist,wideset,widehash,widezset'], ['--mix', 'widelist,wideset,widehash,widezset', '--hooks', '--side', 'handoff,bgsave'],
            ['--small', '--side', 'grow,shrink,handoff'], ['--cache'], ['--cache', '--hooks', '--side', 'handoff'], ['--cache', '--mix', 'long,longlist', '--side', 'bgsave,handoff'],
            ['--mix', 'long', '--kinds', 'mset,get,mget', '--side', 'bgsave'], ['--mix', 'long', '--kinds', 'mset,get,mget,exec', '--side', 'bgsave,handoff', '--hooks']]


def cpus(text):
    out = []
    for part in text.split(','):
        low, _, high = part.partition('-')
        out += range(int(low), int(high or low) + 1)
    return out


def build(cpu_list, name='hunt'):
    """The hunt (or the selftest), compiled when a source is newer: build/history-NAME of the tree (history.mk)."""
    target = HERE.parent.parent / 'build' / f'history-{name}'
    sources = sorted(HERE.glob('*.h')) + [HERE / f'{name}.cc']
    if not target.exists() or any(s.stat().st_mtime > target.stat().st_mtime for s in sources):
        target.parent.mkdir(parents=True, exist_ok=True)
        new = target.with_suffix(f'.{os.getpid()}')
        subprocess.run(['taskset', '-c', cpu_list, 'g++', '-std=c++20', '-O2', '-g', '-Wall', '-Wextra', '-march=native', '-o', new, HERE / f'{name}.cc'], check=True)
        new.rename(target)
    return target


def traceable():
    """A debugger may attach to this process and what it becomes (Yama: any process of the user)."""
    ctypes.CDLL(None).prctl(0x59616d61, ctypes.c_ulong(-1).value, 0, 0, 0)


class Server:
    def __init__(self, options, name, port, cpu_list, arguments):
        self.directory = options.out / f'server-{name}-{port}'
        shutil.rmtree(self.directory, ignore_errors=True)
        self.directory.mkdir(parents=True)
        self.log = self.directory / 'log'
        if options.redis:
            command = [options.redis, '--save', '', '--enable-debug-command', 'yes']
        else:
            command = [options.binary, '--save', '', '--enable-debug-command', 'yes', '--shards', '16', *arguments]
        command = ['taskset', '-c', cpu_list, *command, '--port', str(port), '--bind', '127.0.0.1', '--dir', str(self.directory)]
        self.process = subprocess.Popen(command, stdout=self.log.open('w'), stderr=subprocess.STDOUT,
                                        preexec_fn=traceable if options.keep_hung else None)
        RUNNING.add(self.process)
        end = time.monotonic() + 30
        while time.monotonic() < end:
            if self.process.poll() is not None:
                raise RuntimeError(f'{name}: the server ended, see {self.log}')
            ping = subprocess.run(['redis-cli', '-p', str(port), 'PING'], capture_output=True)
            if ping.stdout.startswith(b'PONG'):
                return
            time.sleep(.1)
        raise RuntimeError(f'{name}: no server, see {self.log}')

    def stop(self):
        RUNNING.discard(self.process)
        self.process.terminate()
        try:
            self.process.wait(20)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()


RUNNING = set()  # processes that this one has started


def witness(hunt, where, out):
    """Servers of a few lines on the same CPUs, until this process ends: when they are late as well, the machine is at fault. For the hunts."""
    seen = out / 'witness'
    seen.unlink(missing_ok=True)
    subprocess.Popen(['taskset', '-c', where, hunt, 'witness', seen, str(min(16, len(cpus(where))))])
    return ['--witness', seen]


def end_early(*_):
    for process in list(RUNNING):
        process.terminate()
    os._exit(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--binary', default=str(HERE.parent.parent / 'build' / 'tomokv'))
    parser.add_argument('--redis')
    parser.add_argument('--minutes', type=float, default=1)
    parser.add_argument('--modes', default='default,strict,readlocal,reorder,one-db,strict-all')
    parser.add_argument('--jobs', type=int, default=2, help='servers at a time: about one for four CPUs. With more, fewer histories get done, and the pauses of a full machine look like those of a server')
    parser.add_argument('--turn', type=float, default=30)
    parser.add_argument('--cpus', default='0-%d' % (os.cpu_count() - 1))
    parser.add_argument('--workers', type=int, default=4)
    parser.add_argument('--port', type=int, default=28900)
    parser.add_argument('--seed', type=int, default=1)
    parser.add_argument('--out', type=pathlib.Path, default=pathlib.Path('.'))
    parser.add_argument('--hunt', help='more arguments of the hunt', default='')
    parser.add_argument('--known', help='open defects that are no report', default=OPEN)
    parser.add_argument('--flavour', action='append', help='arguments of the hunt for every turn, instead of the list that goes round')
    parser.add_argument('--clients', action='store_true', help='connections go to other workers meanwhile, with --client-lb 1; the binary is built with -DTOMO_TEST_CLIENT_MOVE')
    parser.add_argument('--saves', action='store_true', help='a BGSAVE in every turn; a second server (port + 40) starts on the file, which has to hold one moment')
    parser.add_argument('--shrink', action='store_true')
    parser.add_argument('--keep-hung', action='store_true', help='leave a server running that does not answer, for a debugger')
    options = parser.parse_args()
    for sign in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sign, end_early)
    options.out = options.out.resolve()
    options.out.mkdir(parents=True, exist_ok=True)
    (options.out / 'pid').write_text(str(os.getpid()))
    hunt = build(options.cpus)
    everything = cpus(options.cpus)
    modes = ['redis'] if options.redis else options.modes.split(',')
    if unknown := {part for mode in modes for part in mode.split('+')} - {*MODES, 'redis'}:
        parser.error(f'no such mode: {", ".join(sorted(unknown)) or "(empty)"}')
    end = time.monotonic() + options.minutes * 60
    lock = threading.Lock()
    totals = {mode: [0, 0, 0, 0, 0] for mode in modes}  # histories, commands, without an order, undecided, no reply
    flavours = [f.split() for f in options.flavour] if options.flavour else FLAVOURS
    turns = itertools.count()
    beside_them = witness(hunt, options.cpus, options.out)
    failed, hung, extras = [], [], collections.Counter()

    def job(slot):
        while (left := end - time.monotonic()) > 1:
            with lock:
                turn = next(turns)
            mode = modes[turn % len(modes)]
            rules, arguments, extra = ('redis', [], []) if options.redis else mode_of(mode)
            first = (turn * options.workers // 2) % len(everything)
            mine = [everything[(first + i) % len(everything)] for i in range(min(options.workers, len(everything)))]
            port = options.port + slot + options.jobs * hung.count(slot)
            server = keep = None
            said_all = ''
            try:
                server = Server(options, mode, port, ','.join(map(str, mine)), arguments + (['--client-lb', '1'] if options.clients else []))
                command = ['taskset', '-c', options.cpus, hunt, '127.0.0.1', port, '--rules', rules, '--seconds', min(options.turn, left),
                           '--seed', options.seed * 1000 + turn, '--out', options.out, *beside_them, *(['--known', options.known] if options.known else []), *extra, *options.hunt.split()]
                # Every mode meets every flavour, whatever their numbers have in common.
                flavour = [] if options.redis else flavours[(turn // len(modes) + turn % len(modes)) % len(flavours)]
                if '--databases' not in arguments or not any('databases' in word for word in flavour):
                    command += flavour
                beside = (['client'] if options.clients else []) + (['bgsave'] if options.saves else [])
                if beside and '--side' not in command:
                    command += ['--side', beside.pop()]
                if beside:
                    command[command.index('--side') + 1] += ',' + ','.join(beside)
                if options.saves:
                    command += ['--reader', f"{port + 40} /usr/bin/taskset -c {','.join(map(str, mine))} {options.redis or options.binary + ' --shards 16'} --save ''"]
                if not options.shrink:
                    command += ['--no-shrink', '--keep-going']
                hunting = subprocess.Popen(list(map(str, command)), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                RUNNING.add(hunting)
                out, err = hunting.communicate()
                RUNNING.discard(hunting)
                said_all = out
                said = re.search(r'(\d+) histories, (\d+) commands, (\d+) without a legal order, (\d+) undecided', out)
                with lock:
                    for n, what in re.findall(r'^(\d+) (saved files|replies were still held|times a connection|times replies were late, and)', out, re.M):
                        extras[what] += int(n)
                    if said:
                        for i, n in enumerate(said.groups()):
                            totals[mode][i] += int(n)
                    if hunting.returncode:
                        failed.append((mode, turn))
                        if not said:
                            totals[mode][4] += 1
                        log = options.out / f'failed-{mode}-{options.seed * 1000 + turn}.txt'
                        log.write_text(' '.join(map(str, command)) + '\n' + out + err)
                        keep = log.with_suffix('.server')  # what the server printed
                        seeds = re.findall(r'^# (seed .*)$', out, re.M)
                        print(f'{time.strftime("%H:%M:%S")} {mode}: exit {hunting.returncode}, {len(seeds)} reports in {log}: {seeds[0] if seeds else err[-200:]}', flush=True)
            except RuntimeError as problem:
                with lock:
                    failed.append((mode, turn))
                    print(problem, flush=True)
            finally:
                if server and options.keep_hung and 'HANG' in said_all:
                    hung.append(slot)
                    print(f'{mode}: the server that does not answer stays: pid {server.process.pid}, port {port}', flush=True)
                elif server:
                    server.stop()
                    if keep:
                        shutil.copy(server.log, keep)

    threads = [threading.Thread(target=job, args=(slot,)) for slot in range(options.jobs)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    print(f'{"mode":18} {"histories":>10} {"commands":>11} {"no order":>9} {"undecided":>9} {"no reply":>9}')
    for mode in modes:
        print(f'{mode:18} {totals[mode][0]:10} {totals[mode][1]:11} {totals[mode][2]:9} {totals[mode][3]:9} {totals[mode][4]:9}')
    for what, words in (('saved files', 'files of a BGSAVE read'), ('replies were still held', 'replies held by clients with CLIENT TRACKING'),
                        ('times a connection', 'moves of connections'),
                        ('times replies were late, and', 'late replies while a server of a few lines was late as well')):
        if extras[what]:
            print(f'{extras[what]} {words}')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
