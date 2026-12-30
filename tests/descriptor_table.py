#!/usr/bin/env python3
"""No worker waits until the kernel has enlarged the table of descriptors.

  descriptor_table.py --binary build/tomokv --cores 0-3 --port 23400 --output DIR

The threads of a process share one table. When a descriptor does not fit, the kernel doubles it, and the thread that
asked waits 8 to 57 ms for all CPUs (src/core/descriptor_table.h). So it met the first FLUSHALL of a server with
8 workers, which opens small files on all of them, and the connections that needed descriptor 65, 129, 257, 513 ...

The kernel shows the size of the table (FDSize in /proc/PID/status). It has to be there before the first client, must
not change while 1,200 clients come and all workers flush, and has to follow CONFIG SET maxclients. The time of the
slowest client is printed, but it decides nothing: it depends on the machine."""
import argparse
import os
from pathlib import Path
import sys
import time

from persist13_lib import Run, Server

CLIENTS = 1200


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
            process = f'/proc/{server.process.pid}'

            def slots():
                return int(Path(process, 'status').read_text().split('FDSize:')[1].split()[0])
            first = server.conn(30)
            limit = int(first.must('CONFIG', 'GET', 'maxclients')[1])
            boot, took, clients = slots(), [], []
            run.check(f'{label}: slots for {limit} clients at boot', boot, lambda n: n > limit)
            for _ in range(CLIENTS):
                began = time.monotonic()
                clients.append(server.conn(30))
                assert clients[-1].must('PING') == b'PONG'
                took.append((time.monotonic() - began) * 1000)
            for how in ('SYNC', 'ASYNC'): first.must('FLUSHALL', how)
            print(f'{label}: a client takes {sorted(took)[CLIENTS // 2]:.2f} ms, the slowest {max(took):.1f}', flush=True)
            run.check(f'{label}: descriptors in use', len(os.listdir(process + '/fd')), lambda n: n > CLIENTS)
            run.check(f'{label}: slots after {CLIENTS} clients', slots(), boot)
            more = 2 * boot
            first.must('CONFIG', 'SET', 'maxclients', more)
            until = time.monotonic() + 10
            while slots() <= more and time.monotonic() < until: time.sleep(.01)
            run.check(f'{label}: slots after CONFIG SET maxclients {more}', slots(), lambda n: n > more)
            for client in clients: client.close()
            first.close()
    return bool(run.finish('descriptor_table'))


if __name__ == '__main__':
    sys.exit(main())
