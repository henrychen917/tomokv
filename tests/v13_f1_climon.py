"""Stop a real remover at its last pre-writer point and observe its first publication."""
from pathlib import Path
import subprocess
import sys

source = Path(sys.argv[1])
lines = source.read_text().splitlines()
commands = [
    'set debuginfod enabled off',
    'tbreak tomo::Server::climon_monitor_removed',
    'run',
]
if any('climon_armed_.exchange(armed,' in line for line in lines):
    # Original loop permits another complete writer between sampling and exchange.
    [exchange] = [i for i, line in enumerate(lines, 1) if 'climon_armed_.exchange(armed,' in line]
    assert 'current = snapshot()' in lines[exchange]
    commands += [f'tbreak {source}:{exchange}', 'continue', 'call (void)arm_reply()',
                 f'tbreak {source}:{exchange + 1}', 'continue']
else:
    # With serialization the last legal interruption is before writer acquisition.
    # Stop inside the actual publish, require the lock still held and read just
    # after the store, before the remover can drop it or make a second store.
    [store] = [i for i, line in enumerate(lines, 1) if 'climon_armed_.store(armed,' in line]
    commands += ['call (void)arm_reply()', f'tbreak {source}:{store}', 'continue',
                 'next', 'call (void)check_writer()']
commands += ['call (void)observe_reply()', 'continue']
args = ['gdb', '-nx', '-batch', '--return-child-result']
for command in commands:
    args += ['-ex', command]
sys.exit(subprocess.run([*args, sys.argv[2]], timeout=60).returncode)
