"""Replay the legacy boot assertions with explicit issuer binding and fault controls.

Only the throwaway copy under build/ is changed. The old harness instantiates
naked rings, omitting even the owner's tracking call at five of its six sites.
"""
from pathlib import Path
import resource
import signal
import subprocess


def main():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    out = Path('build/t0/controls')
    out.mkdir(parents=True, exist_ok=True)
    text = Path('tests/uringfallback_unit.cc').read_text()
    marker = 'Ring ex; Ring io;'
    pieces = text.split(marker)
    # Two unpinned workers, one reduced, one pinned, then reverse CPU order.
    workers = [0, 1, 0, 0, 1, 0]
    assert len(pieces) == len(workers) + 1 and text.count('ex.track_owned_completions();') == 1
    fixture = out / 'bound.cc'
    with fixture.open('w') as f:
        f.write(pieces[0])
        for worker, body in zip(workers, pieces[1:], strict=True):
            f.write(f'{marker} ex.bind_entry_counters({worker}, true); '
                    f'io.bind_entry_counters({worker}, false); ')
            if 'ex.track_owned_completions();' not in body:
                f.write('ex.track_owned_completions();')
            f.write(body)
    wrap = ['-Wl,--wrap=io_uring_' + n for n in ('queue_init_params', 'queue_exit', 'enable_rings')]
    for name, flags, witness in (
            ('bound', [], ''),
            ('db0', ['-DTOMO_SINGLE_DATABASE=1', '-Dtomo=tomo_db0'], ''),
            ('reduction', ['-DTOMO_URING_NEGATIVE_CONTROL'], '4096,2048,1024,512,256,128,64,64'),
            ('rollback', ['-DTOMO_URING_KEEP_RESERVATIONS_CONTROL'], 'g_boot_rings.rings.empty()')):
        exe = out / name
        subprocess.run(['g++', '-std=c++20', '-O2', '-I.', *flags, fixture,
                        'src/net/uring_boot.cc', *wrap, '-luring', '-pthread', '-o', exe], check=True)
        run = subprocess.run([exe], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        print(name, run.returncode, run.stdout, end='')
        if witness:
            assert run.returncode == -signal.SIGABRT and witness in run.stdout
        else:
            assert run.returncode == 0 and 'uringfallback unit: PASS' in run.stdout


if __name__ == '__main__':
    main()
