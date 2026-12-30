#!/usr/bin/env python3
"""SIGHUP does not end the server (PERSIST.16).

Redis ignores it, so terminals that hang up, supervisors and log rotation scripts may send it. TomoKV died
of it at once: no final save, no drain of the log. It is ignored from before the data are loaded."""
import argparse
from pathlib import Path
import signal
import sys
import time

from persist13_lib import LEGS, Run, Server


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='uring,strict,epoll')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for leg in args.legs.split(','):
        with Server(run, leg, ['--appendonly', 'yes', '--appendfsync', 'everysec'] + LEGS[leg]) as server:
            c = server.conn()
            for i in range(200):
                server.process.send_signal(signal.SIGHUP)
                if i % 20 == 0: time.sleep(.01)
                if not server.alive(): break
                c.cmd('SET', 'k:%d' % i, i)
            time.sleep(.1)
            run.check(leg + ': alive after 200 signals', server.alive(), True)
            if server.alive():
                run.check(leg + ': and serving', (c.cmd('PING'), c.cmd('DBSIZE')), (b'PONG', 200))
            c.close()
            run.check(leg + ': SIGTERM still ends it cleanly', server.stop(), 0)
    return bool(run.finish('persist13_hup'))


if __name__ == '__main__':
    sys.exit(main())
