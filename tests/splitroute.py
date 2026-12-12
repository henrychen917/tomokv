#!/usr/bin/env python3
"""Run a gate Python driver with split-mode/FLIP server boots routed to tomokv-split.

splitout: split mode (2s) and the FLIP controller live only in the tomokv-split TEST executable;
the default tomokv refuses them at boot. tests/gate.sh routes its own server boots with
split_image (launch, reject_boot, tlsboot, zcboot); this is the same rule for the servers a
Python driver starts itself. A subprocess argv that executes the candidate tomokv (or its ASAN
image), directly or behind taskset/setarch/timeout/env, and whose own arguments select split mode
or FLIP (--thread-mode 2s|split, --ratio, --flip-auto 1) and do not request strict order
(--strict-order 1: tomokv's strict engine, which refuses split mode) executes the candidate's tomokv-split
(or its ASAN image) instead, directly: no wrapper process, no re-exec. Every other argv is left
untouched, so fused boots keep the default tomokv and a split boot of any other image still
reaches that image. Each routed boot is logged to stderr. A nested Python driver the driver starts
(`python3 SCRIPT.py ...`) runs under this router too, so its own boots follow the same rule.

  python3 tests/splitroute.py DRIVER.py [driver arguments...]
  python3 tests/splitroute.py --self-test

Environment (exported by tests/gate.sh): GATE_CANDIDATE_BINARY, GATE_SPLIT_BINARY and, when set,
GATE_ASAN_BINARY_ROUTE with GATE_SPLIT_ASAN_BINARY.
"""
import os
import runpy
import subprocess
import sys

PREFIXES = {'taskset', 'setarch', 'timeout', 'env', 'nice', 'stdbuf', 'chrt', 'numactl', 'strace', 'prlimit'}
SELF = os.path.abspath(__file__)


def nested_driver(argv):
    """argv runs a Python script directly (python3 SCRIPT.py ...): run it under this router."""
    if len(argv) < 2 or not argv[1].endswith('.py') or os.path.abspath(argv[1]) == SELF:
        return None
    interpreter = os.path.basename(argv[0])
    if not (interpreter.startswith('python') or os.path.realpath(argv[0]) == os.path.realpath(sys.executable)):
        return None
    return [argv[0], SELF] + argv[1:]


def requests_strict(arguments):
    """--strict-order 1 on the command line, or (absent a command-line value) in the configuration
    file named by the first argument: the command line overrides the file, as in the parser."""
    value, previous = None, None
    for arg in arguments:
        if previous == '--strict-order':
            value = arg
        elif arg.startswith('--strict-order='):
            value = arg.split('=', 1)[1]
        previous = arg
    if value is None and arguments and not arguments[0].startswith('-'):
        try:
            for line in open(arguments[0], encoding='utf-8', errors='replace'):
                words = line.split('#', 1)[0].split()
                if len(words) == 2 and words[0] == 'strict-order':
                    value = words[1]
        except OSError:
            pass
    return value == '1'


def selects_split(arguments):
    # A strict boot (strict-order 1) always targets tomokv, which holds the strict engine and
    # refuses split mode: strict + 2s boots test that refusal, so they are never routed.
    if requests_strict(arguments):
        return False
    previous = None
    for arg in arguments:
        if (previous, arg) in (('--thread-mode', '2s'), ('--thread-mode', 'split'), ('--flip-auto', '1')):
            return True
        if arg in ('--ratio', '--thread-mode=2s', '--thread-mode=split', '--flip-auto=1') or \
                arg.startswith('--ratio='):
            return True
        previous = arg
    return False


def routes():
    pairs = {}
    for default, split in (('GATE_CANDIDATE_BINARY', 'GATE_SPLIT_BINARY'),
                           ('GATE_ASAN_BINARY_ROUTE', 'GATE_SPLIT_ASAN_BINARY')):
        if os.environ.get(default) and os.environ.get(split):
            pairs[os.path.realpath(os.environ[default])] = os.environ[split]
    return pairs


def route(argv, pairs=None):
    """Return argv with a split/FLIP boot of a routed default image replaced by its split image."""
    pairs = routes() if pairs is None else pairs
    if not pairs or not isinstance(argv, (list, tuple)) or not argv:
        return argv
    argv = [os.fspath(a) if isinstance(a, os.PathLike) else a for a in argv]
    if not all(isinstance(a, (str, bytes)) for a in argv):
        return argv
    # Inspect decoded copies; preserve binary passwords and every non-image argument.
    decoded = [os.fsdecode(a) for a in argv]
    nested = nested_driver(decoded)
    if nested is not None:
        return nested
    for index, arg in enumerate(decoded):
        real = os.path.realpath(arg) if os.sep in arg else None
        if real in pairs:
            if selects_split(decoded[index + 1:]):
                sys.stderr.write(f'splitroute: split/FLIP boot of {arg} runs {pairs[real]}\n')
                return argv[:index] + [pairs[real]] + argv[index + 1:]
            return argv
        if index == 0 and os.path.basename(arg) not in PREFIXES:
            return argv
    return argv


def install():
    original = subprocess.Popen.__init__

    def init(self, args, *rest, **kwargs):
        return original(self, route(args), *rest, **kwargs)

    subprocess.Popen.__init__ = init


def self_test():
    pairs = {os.path.realpath('/opt/x/tomokv'): '/opt/x/split/tomokv-split'}
    split = '/opt/x/split/tomokv-split'
    cases = [
        (['/opt/x/tomokv', '--port', '1', '--thread-mode', '2s'], split, 0),
        (['taskset', '-c', '0-7', '/opt/x/tomokv', '--ratio', '6:2'], split, 3),
        (['strace', '-f', '-o', '/tmp/trace', 'taskset', '-c', '0-7', '/opt/x/tomokv', '--thread-mode', '2s'], split, 7),
        (['prlimit', '--nofile=200:200', 'taskset', '-c', '0-7', '/opt/x/tomokv', '--thread-mode', '2s'], split, 5),
        (['/opt/x/tomokv', '--thread-mode', '2s', '--requirepass', b'cli-password'], split, 0),
        (['setarch', 'x86_64', '-R', 'taskset', '-c', '1', '/opt/x/tomokv', '--flip-auto', '1'], split, 6),
        (['/opt/x/tomokv', '--thread-mode', '1s', '--flip-auto', '0'], '/opt/x/tomokv', 0),
        (['/opt/x/tomokv', '--port', '1'], '/opt/x/tomokv', 0),
        (['/opt/x/other', '--thread-mode', '2s'], '/opt/x/other', 0),
        (['python3', '/opt/x/tomokv', '--ratio', '1:1'], '/opt/x/tomokv', 1),
        (['/opt/x/tomokv', '--requirepass', '2s', '--thread-mode=split'], split, 0),
        (['/opt/x/tomokv', '--thread-mode', '2s', '--strict-order', '1'], '/opt/x/tomokv', 0),
        (['/opt/x/tomokv', '--thread-mode', '2s', '--strict-order', '1', '--strict-order', '0'], split, 0),
    ]
    for argv, expected, at in cases:
        got = route(argv, pairs)
        assert got[at] == expected, (argv, got)
        assert len(got) == len(argv) and all(a == b for i, (a, b) in enumerate(zip(argv, got)) if i != at), got
    import tempfile
    with tempfile.NamedTemporaryFile('w', suffix='.conf') as conf:
        conf.write('strict-order 1\natomic 1\n')
        conf.flush()
        argv = ['/opt/x/tomokv', conf.name, '--thread-mode', '2s', '--ratio', '6:2']
        assert route(argv, pairs) == argv, 'a strict configuration file stays on tomokv'
        argv = ['/opt/x/tomokv', conf.name, '--thread-mode', '2s', '--strict-order', '0']
        assert route(argv, pairs)[0] == split, 'the command line overrides the file'
    assert route('string command', pairs) == 'string command'
    assert route([], pairs) == []
    nested = route(['python3', 'tests/flipfix7.py', '--binary', '/opt/x/tomokv'], pairs)
    assert nested == ['python3', SELF, 'tests/flipfix7.py', '--binary', '/opt/x/tomokv'], nested
    assert route(['python3', SELF, 'tests/x.py'], pairs) == ['python3', SELF, 'tests/x.py']
    assert route(['python3', '-c', 'pass'], pairs) == ['python3', '-c', 'pass']
    print('PASS splitroute self-test (13 argv shapes, a configuration file and nested drivers)')
    return 0


def main():
    if len(sys.argv) >= 2 and sys.argv[1] == '--self-test':
        return self_test()
    if len(sys.argv) < 2:
        sys.stderr.write(__doc__)
        return 2
    install()
    script = os.path.abspath(sys.argv[1])
    sys.argv = sys.argv[1:]
    sys.path.insert(0, os.path.dirname(os.path.abspath(script)))
    runpy.run_path(script, run_name='__main__')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
