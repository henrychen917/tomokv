#!/usr/bin/env python3
"""Build small serverless negative controls. Invoke only through lk-build.

Requires the positive lane targets to have been built first. Mutations stay in
build/gatefix-controls; production sources and objects are never overwritten.
"""
from pathlib import Path
import os
import shlex
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/gatefix-controls'
OUT.mkdir(parents=True, exist_ok=True)


def run(cmd, log, sanitizer=False):
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1', UBSAN_OPTIONS='halt_on_error=1') \
        if sanitizer else None
    result = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, env=env)
    log.write_text(result.stdout)
    return result


def objects(directory):
    return sorted(str(p) for p in (ROOT / directory).glob('src/*/*.o')) + \
        sorted(str(p) for p in (ROOT / directory).glob('third_party/lua/helpers/*.o'))


def control(name, file, old, new, fixture, case, witness, sanitizer=False):
    dest = OUT / name
    dest.mkdir(exist_ok=True)
    shutil.copytree(ROOT / 'src', dest / 'src', dirs_exist_ok=True)
    shutil.copytree(ROOT / 'tests', dest / 'tests', dirs_exist_ok=True)
    if not (dest / 'third_party').exists():
        (dest / 'third_party').symlink_to(ROOT / 'third_party', target_is_directory=True)
    path = dest / file
    text = path.read_text()
    assert text.count(old) == 1, (name, text.count(old))
    path.write_text(text.replace(old, new))
    obj = dest / 'control.o'
    if sanitizer:
        flags = ['-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-march=native', '-pthread',
                 '-fno-omit-frame-pointer', '-no-pie', '-DTOMO_MDBQSBR_TEST',
                 '-DTOMO_CORE_CONCURRENCY_TEST', '-fsanitize=address,undefined']
        libs = objects('build/mdbqsbr-asan')
        source = dest / fixture
    else:
        # Keep the production translation unit's exact compiler flags/budgets.
        recipe = subprocess.check_output(['make', '-n', '-B', 'build/src/cmd/t_server.o'],
                                         cwd=ROOT, text=True)
        cmd = next(shlex.split(line) for line in recipe.splitlines()
                   if line.startswith('g++ ') and ' -c src/cmd/t_server.cc ' in line)
        flags = cmd[1:cmd.index('-c')]
        libs = [p for p in objects('build') if not p.endswith(('/main.o', '/t_server.o', '/version.o'))]
        source = path
    result = run(['g++', *flags, '-I' + str(dest), '-I.', '-c', str(source), '-o', str(obj)],
                 dest / 'compile.log')
    assert result.returncode == 0, f'{name}: compile failed: {dest}/compile.log'
    binary = dest / 'unit'
    fixture_obj = [] if sanitizer else [str(ROOT / 'build/tests/at15_unit.o')]
    wrap = ['-Wl,--wrap=_ZN4tomo11AofProducer19record_database_mapEPKhm'] if 'mdbqsbr' in fixture else []
    result = run(['g++', *flags, *fixture_obj, str(obj), *libs, '-o', str(binary),
                  '-ljemalloc', '-luring', '-pthread', '-lssl', '-lcrypto', '-lm', *wrap],
                 dest / 'link.log')
    assert result.returncode == 0, f'{name}: link failed: {dest}/link.log'
    result = run([str(binary), *case], dest / 'run.log', sanitizer)
    assert result.returncode != 0 and witness in result.stdout, (name, result.returncode, result.stdout)
    print(f'PASS negative control {name}: exit={result.returncode}, witness={witness}', flush=True)


if __name__ == '__main__':
    missing_ring = run([
        'g++', '-fsanitize=address,undefined', '-no-pie',
        str(ROOT / 'build/mdbqsbr-asan/tests/core_concurrency_unit.o'),
        *[p for p in objects('build/mdbqsbr-asan') if not p.endswith('/uring_boot.o')],
        '-o', str(OUT / 'missing-ring'), '-luring', '-pthread', '-lssl', '-lcrypto', '-lm'],
        OUT / 'missing-ring.log')
    assert missing_ring.returncode != 0 and 'g_ring_boot_fallback' in missing_ring.stdout
    print('PASS negative control missing-ring: link rejects absent uring_boot.o', flush=True)
    control('info-before-header', 'src/cmd/t_server.cc',
            '    std::string body;\n    uint64_t keys =',
            '    std::string body;\n    if (want_stats) body += "split_drains_bounded:0\\r\\n";\n    uint64_t keys =',
            'tests/at15_unit.cc', ['1s', 'info'], 'INFO counter belongs inside Stats')
    control('unbound-exit', 'src/core/io_loop.h',
            'if (fused_executor_) fused_executor_->long_yield_rotation(true);',
            'fused_executor_->long_yield_rotation(true);',
            'tests/mdbqsbr_unit.cc', ['coverage', '0'], 'member call on null pointer', True)
    control('bypass-lane-cap', 'src/core/ex_loop.h',
            'const uint32_t cap = srv_->debug_read_local_lane_cap();',
            'const uint32_t cap = 0;',
            'tests/core_concurrency_unit.cc', ['lanefull'],
            'capped pressure must exceed uncapped pressure', True)
