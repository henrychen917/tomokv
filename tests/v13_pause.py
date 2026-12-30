#!/usr/bin/env python3
"""Long reads that go on in slices (docs/design/long-reads.md): the live tests, with servers of their own.

  --case same    every family of commands against Redis 7.4 beside other connections, default and strict order
  --case pairs   paused reads beside what shares their state: writers, moves, kills, saves, transactions, holds
  --case rate    long reads alone cost what the same reads cost undivided, and a short command does not wait for them

The tests themselves are v13_pause_diff.py, v13_pause_pairs.py and v13_pause_rate.py. They take the port of a
running server and can be started by hand; what each checks is said there."""
import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

from authfix import Run, Server, listeners

HERE = Path(__file__).resolve().parent
# Sizes on both sides of every encoding limit and of a slice. The oracle takes its time for the algebra and the
# LCS of large inputs; docs/design/long-reads.md names the sizes that a change of a family is tested with.
SIZES = {'multi': '1,129,1024'}
OTHERS = '0,1,10,128,129,513,4096'


def cpus(text):
    out = []
    for part in text.split(','):
        first, _, last = part.partition('-')
        out += range(int(first), int(last or first) + 1)
    return out


def one_worker(cores):
    """One CPU for a server with one worker, and the others for the load, without the other half of that core."""
    every = cpus(cores)
    pair = cpus(Path('/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list' % every[0]).read_text().strip())
    return str(every[0]), ','.join(str(c) for c in every if c not in pair) or cores


class Cases:
    def __init__(self, args):
        self.args = args
        self.run = Run(args, args.binary)
        self.failed = 0

    def script(self, label, cores, name, *argv, pauses=True, **env):
        start = time.monotonic()
        done = subprocess.run(['taskset', '-c', cores, sys.executable, '-B', str(HERE / name), *map(str, argv)],
                              cwd=HERE, env=dict(os.environ, **env), text=True, errors='replace',
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (self.run.path / (label.replace(' ', '_') + '.log')).write_text(done.stdout)
        out = done.stdout.splitlines()
        lines = [x for x in out if x.startswith(('FAIL', 'DIFF', 'Traceback')) or 'rror' in x]
        # A comparison in which nothing paused proves nothing, and one that leaves versions behind is wrong.
        for total in [x for x in out if x.startswith('TOTAL')]:
            if pauses and ' paused commands 0,' in total or not total.endswith('pins left 0'):
                lines.append(total)
        bad = done.returncode != 0 or bool(lines)
        self.failed += bad
        print('%s %s (%.0f s)%s' % ('FAIL' if bad else 'ok  ', label, time.monotonic() - start,
                                   ''.join('\n     ' + x[:300] for x in lines[:20])), flush=True)

    def server(self, label, cores, *options):
        keep, self.run.args.cores = self.run.args.cores, cores
        try:
            return Server(self.run, label.replace(' ', '_'), '1s',
                          extra=('--enable-debug-command', 'yes', *options))
        finally:
            self.run.args.cores = keep

    def same(self):
        port, cores = self.args.port, self.args.cores
        assert not listeners(port + 1), ('occupied port', port + 1)
        data = self.run.path / 'redis'
        data.mkdir()
        with (data / 'log').open('wb') as log:
            oracle = subprocess.Popen(['taskset', '-c', cores, str(self.args.oracle), '--bind', '127.0.0.1', '--port',
                                       str(port + 1), '--save', '', '--appendonly', 'no', '--dir', str(data)],
                                      stdout=log, stderr=log, env=dict(os.environ, LC_ALL='C'))
        try:
            for name, options in (('default order', ()), ('strict order', ('--strict-order', '1'))):
                with self.server(name, cores, *options):
                    for family in ('list', 'set', 'zset', 'multi', 'rest'):
                        # In strict order a read of several keys is one unit and runs in one step.
                        self.script('%s %s' % (name, family), cores, 'v13_pause_diff.py', port, port + 1, family,
                                    'busy', pauses=not (options and family == 'multi'),
                                    PDIFF_SIZES=SIZES.get(family, OTHERS))
        finally:
            oracle.terminate()
            oracle.wait()

    def pairs(self):
        port, cores = self.args.port, self.args.cores
        for name, options, tests in (
                ('default', (), 'tracking script together silent parts kill moves objects torn atomics'),
                # Keep every collection packed well above the learned slice size.
                ('packed', ('--hash-max-listpack-entries', '2048', '--set-max-listpack-entries', '2048',
                            '--zset-max-listpack-entries', '2048', '--list-max-listpack-size', '2048'), 'packed'),
                ('reorder', ('--reorder', '1'), 'held silent parts moves objects atomics kill'),
                ('read-local', ('--read-local', '1'), 'views silent moves objects'),
                ('strict order', ('--strict-order', '1'),
                 'script together silent parts kill moves objects torn atomics')):
            with self.server(name, cores, *options):
                self.script(name, cores, 'v13_pause_pairs.py', port, *tests.split())

    def rate(self):
        server, load = one_worker(self.args.cores)
        with self.server('rate', server):
            self.script('rate', load, 'v13_pause_rate.py', self.args.port)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--oracle', type=Path, default='redis-server')
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--case', choices=('same', 'pairs', 'rate'), required=True)
    args = p.parse_args()
    os.environ['LC_ALL'] = 'C'
    cases = Cases(args)
    getattr(cases, args.case)()
    print('v13_pause %s: %d failed' % (args.case, cases.failed))
    sys.exit(cases.failed != 0)


if __name__ == '__main__':
    main()
