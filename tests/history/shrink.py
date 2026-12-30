#!/usr/bin/env python3
"""The smallest program that still brings the server down, or leaves a reply out:

  shrink.py FILE --binary IMAGE --hunt HUNT [--rules default] [--tries 3000] [--seconds 20] [--cpus 0-3] [--port 28990] [-- SERVER ARGS...]

A server that has crashed or hangs serves nobody any more, so every attempt gets a fresh one. (Histories without a legal
order leave the server alone: the hunt makes those smaller itself.) Prints the program at the end."""
import argparse
import pathlib
import subprocess
import sys
import tempfile
import time


def parse(text):
    """Lines of the program; those of clients split into commands, a transaction being one."""
    out = []
    for line in text.splitlines():
        if line.startswith('end'):
            break
        if not line or line.startswith('#'):
            continue
        head, _, rest = line.partition(' ')
        if head != 'start' and not (head[0] == 'c' and head[1:].isdigit()):
            out.append((line, None))
            continue
        at = ''
        if head != 'start':
            at, _, rest = rest.partition(' ')
        ops, inside = [], None
        for word in rest.split(' ; '):
            word = word.strip()
            if word == 'MULTI':
                inside = []
            elif word == 'EXEC':
                ops.append(('exec', inside))
                inside = None
            elif inside is not None:
                inside.append(word)
            elif word:
                ops.append(('one', [word]))
        out.append((f'{head} {at}'.strip(), ops))
    return out


def write(program):
    lines = []
    for head, ops in program:
        if ops is None:
            lines.append(head)
        elif ops:
            lines.append(head + ' ' + ' ; '.join(c[0] if kind == 'one' else ' ; '.join(['MULTI', *c, 'EXEC']) for kind, c in ops))
    return '\n'.join(lines) + '\nend\n'


def main():
    argv = sys.argv[1:]
    server_arguments = argv[argv.index('--') + 1:] if '--' in argv else []
    argv = argv[:argv.index('--')] if '--' in argv else argv
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('file')
    parser.add_argument('--binary', required=True)
    parser.add_argument('--hunt', required=True)
    parser.add_argument('--rules', default='default')
    parser.add_argument('--tries', type=int, default=3000)
    parser.add_argument('--seconds', type=float, default=20)
    parser.add_argument('--cpus', default='0-3')
    parser.add_argument('--port', type=int, default=28990)
    options = parser.parse_args(argv)
    work = pathlib.Path(tempfile.mkdtemp(prefix='shrink.', dir='.')).resolve()

    def ends(program):
        """How it ends: 5 the server went away, 1 a reply did not come, 0 nothing happened."""
        (work / 'program.txt').write_text(write(program))
        server = subprocess.Popen(['taskset', '-c', options.cpus, options.binary, '--port', str(options.port), '--bind', '127.0.0.1', '--dir', str(work),
                                   '--enable-debug-command', 'yes', '--save', '', '--shards', '16', *server_arguments],
                                  stdout=(work / 'log').open('w'), stderr=subprocess.STDOUT)
        try:
            for _ in range(100):
                if subprocess.run(['redis-cli', '-p', str(options.port), 'PING'], capture_output=True).stdout.startswith(b'PONG'):
                    break
                time.sleep(.05)
            try:
                return subprocess.run([options.hunt, '127.0.0.1', str(options.port), '--rules', options.rules, '--replay', str(work / 'program.txt'),
                                       '--tries', str(options.tries), '--timeout-ms', '3000'], capture_output=True, timeout=options.seconds).returncode
            except subprocess.TimeoutExpired:
                return 0
        finally:
            server.kill()
            server.wait()

    program = parse(open(options.file).read())
    wanted = ends(program)
    if wanted not in (1, 5):
        sys.exit(f'the program does not fail (exit {wanted})')
    print(f'fails with exit {wanted}; making it smaller', file=sys.stderr)

    def smaller(p):
        for i in range(len(p) - 1, -1, -1):
            head, ops = p[i]
            if head.startswith('place') or head.startswith('scale'):
                continue
            yield p[:i] + p[i + 1:]
            for j in range(len(ops or []) - 1, -1, -1):
                if len(ops) > 1:
                    yield p[:i] + [(head, ops[:j] + ops[j + 1:])] + p[i + 1:]
                kind, commands = ops[j]
                for c in range(len(commands) - 1, -1, -1):
                    if kind == 'exec' and len(commands) > 1:
                        yield p[:i] + [(head, ops[:j] + [(kind, commands[:c] + commands[c + 1:])] + ops[j + 1:])] + p[i + 1:]

    again = True
    while again:
        again = False
        for candidate in smaller(program):
            if ends(candidate) == wanted:
                program, again = candidate, True
                print(f'{len(write(program).splitlines())} lines, {sum(len(ops) for _, ops in program if ops)} commands', file=sys.stderr, flush=True)
                break
    print(write(program))


if __name__ == '__main__':
    main()
