#!/usr/bin/env python3
"""A save ends with its last owner, and not at the next beat of the cron.

  save_ends.py --binary build/tomokv --cores 0-3 --port 23400 --output DIR

The writer of a save sleeps when it has taken every frame. An owner says one pass after its last frame that it is
through, and in between it can have done other work, here a script of 1 ms. Then only the footer is missing, and that
owner has to wake the writer. It did not, and the save ended up to 100 ms late. BGSAVE had its answer long ago, but
SWAPDB, and whatever else needs all workers, waits for the end of the save.

So one worker is busy with short scripts and the others have nothing to do. How long do BGSAVE and SWAPDB take
together? The files are in memory, so no disk is measured."""
import argparse
from pathlib import Path
import sys
import threading
import time

from persist13_lib import LOOP, Run, Server

ROUNDS = 60


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    run = Run(args, memory=True)
    for label, extra in (('epoll', ['--net-io', 'epoll']), ('ring', [])):
        with Server(run, label, ['--shards', '16', *extra]) as server:
            conns = [server.conn(30) for _ in range(9)]
            conns[0].must('MSET', *(x for i in range(200) for x in (f'k{i}', 'v' * 100)))
            probe = 5_000_000
            began = time.monotonic()
            assert conns[0].must('EVAL', LOOP, 1, 'k0', probe) == probe
            turns, took = int(probe * .001 / (time.monotonic() - began)), []
            for i in range(ROUNDS):
                saver, script, swap = (conns[(i + part) % 9] for part in (0, 3, 6))
                stop = threading.Event()

                def scripts():
                    while not stop.is_set(): script.must('EVAL', LOOP, 1, f'k{i}', turns)
                other = threading.Thread(target=scripts)
                other.start()
                time.sleep(.003)
                began = time.monotonic()
                saver.send('BGSAVE')
                saved = saver.read()
                swap.send('SWAPDB', 2, 3)
                answers = [saved, swap.read()]
                assert answers == [b'Background saving started', b'OK'], answers
                took.append((time.monotonic() - began) * 1000)
                stop.set()
                other.join()
            took.sort()
            print(f'{label}: a save and a swap, median {took[ROUNDS // 2]:.1f} ms, 80% {took[ROUNDS * 8 // 10]:.1f}, '
                  f'longest {[round(t) for t in took[-5:]]}', flush=True)
            run.check(f'{label}: rounds of more than 40 ms, of {ROUNDS}', sum(t > 40 for t in took), lambda n: n <= 3)
            for conn in conns: conn.close()
    return bool(run.finish('save_ends'))


if __name__ == '__main__':
    sys.exit(main())
