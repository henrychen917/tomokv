#!/usr/bin/env python3
"""ACL SETUSER that takes a channel away closes a client whose SUBSCRIBE is still under way.

The subscriber sends SUBSCRIBE with many channels, another connection takes them away at once. When
SETUSER has answered, the subscriber is closed, or its SUBSCRIBE was refused: it never listens on."""
import argparse
from pathlib import Path
import sys

from authfix import Resp, Run, Server


def frame(*words):
    return b'*%d\r\n' % len(words) + b''.join(b'$%d\r\n%s\r\n' % (len(w), w) for w in words)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--rounds', type=int, default=400)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.databases, left = 16, 0
    run = Run(args, args.binary)
    for leg, extra in (('uring', []), ('epoll', ['--net-io', 'epoll']), ('strict', ['--strict-order', '1'])):
        with Server(run, leg, '1s', extra=extra) as server, Resp(server.port) as admin:
            survived = refused = 0
            for i in range(args.rounds):
                verb = (b'SUBSCRIBE', b'PSUBSCRIBE', b'SSUBSCRIBE')[i % 3]
                admin.cmd('ACL', 'SETUSER', 'lu', 'reset', 'on', '>p', '+@all', '~*', 'resetchannels', '&c*')
                with Resp(server.port) as sub:
                    sub.cmd('AUTH', 'lu', 'p')
                    sub.sock.sendall(frame(verb, *(b'c%d-%d' % (i, n) for n in range(64))))
                    admin.cmd('ACL', 'SETUSER', 'lu', 'resetchannels', '&other')
                    try:
                        first = sub.read()
                        if isinstance(first, Exception) or 'NOPERM' in str(first):
                            refused += 1
                            continue
                        for _ in range(63): sub.read()
                        sub.sock.sendall(frame(b'PING'))
                        sub.read()
                        survived += 1
                    except (AssertionError, OSError):
                        pass  # closed, as it has to be
            print(f'{leg}: {args.rounds} rounds, {refused} refused, {survived} listen on', flush=True)
            left += survived
    print(f'acl_subscribe_kill: {left} subscribers survived', flush=True)
    return bool(left)


if __name__ == '__main__':
    sys.exit(main())
