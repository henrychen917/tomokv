#!/usr/bin/env python3
"""strict6single runtime evidence: the unused engine allocates nothing and starts no thread.

Default mode, the one executable against the two-executable default build (strictv a6e0ed4802)
with the same configuration: the same threads; no child process; and, read from
/proc/<pid>/pagemap, no page of the strict engine's .bss resident and no page of its writable
data written other than those the dynamic loader relocates. jemalloc allocator_allocated is
recorded on both (supporting evidence; it drifts with time after boot). The strict engine's static initializers
(kept out of .init_array) would write both; its code never runs.
Strict mode, the one executable against the former tomokv-strict booted directly: the same
threads (the default engine started none); the allocator_allocated difference is what the default
engine's static initializers and its configuration parse left behind before the selection.
Servers: LC_ALL=C, CPU-pinned, stopped by their own PID.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import time
import _lib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from lbstall_artifacts import Elf

PAGE = 4096


@contextlib.contextmanager
def server(binary, args, cores, port, out):
    out.mkdir(parents=True, exist_ok=True)
    argv = ['taskset', '-c', cores, str(binary), '--port', str(port), *map(str, args)]
    with (out / 'server.log').open('w') as log:
        proc = subprocess.Popen(argv, cwd=out, env={**os.environ, 'LC_ALL': 'C'}, stdout=log, stderr=subprocess.STDOUT)
        (out / 'boot.json').write_text(json.dumps(dict(argv=argv, pid=proc.pid, LC_ALL='C'), indent=2))
        try:
            _lib.wait_ready('127.0.0.1', port, process=proc, log_path=out / 'server.log', timeout=30).close()
            time.sleep(1.0)  # every worker has started and parked
            yield proc
        finally:
            if proc.poll() is None: proc.terminate()
            try: proc.wait(timeout=30)
            except subprocess.TimeoutExpired: proc.kill(); proc.wait()
            (out / 'exit.json').write_text(json.dumps(dict(pid=proc.pid, returncode=proc.returncode)))


def threads(pid):
    names = []
    for task in sorted(Path(f'/proc/{pid}/task').iterdir(), key=lambda p: int(p.name)):
        try: names.append((task / 'comm').read_text().strip())
        except FileNotFoundError: pass
    return names


def children(pid):
    return [c for task in Path(f'/proc/{pid}/task').iterdir()
            for c in ((task / 'children').read_text().split() if (task / 'children').exists() else [])]


def allocated(port):
    """jemalloc allocator_allocated on one connection (each new connection retains its own state)."""
    c = _lib.Conn('127.0.0.1', port)
    samples = []
    for _ in range(5):
        samples.append(int(_lib.info(c, 'memory')['allocator_allocated']))
        time.sleep(0.2)
    c.close()
    return min(samples), samples


def same_threads(a, b, exe_a, exe_b):
    """Same thread count and names; the main thread's name is the executable's own (comm)."""
    norm = lambda names, exe: sorted('<exe>' if n == Path(exe).name[:15] else n for n in names)
    return len(a) == len(b) and norm(a, exe_a) == norm(b, exe_b)


def load_base(pid, binary):
    real = os.path.realpath(binary)
    for line in Path(f'/proc/{pid}/maps').read_text().splitlines():
        parts = line.split()
        if len(parts) >= 6 and os.path.realpath(parts[5]) == real and int(parts[2], 16) == 0:
            return int(parts[0].split('-')[0], 16)
    raise AssertionError('load base not found')


def pagemap(pid, start, end):
    """(present, file_or_shared) for each whole page in [start, end)."""
    first = (start + PAGE - 1) // PAGE; last = end // PAGE
    rows = []
    if last <= first:
        return rows
    with open(f'/proc/{pid}/pagemap', 'rb') as f:
        f.seek(first * 8)
        data = f.read((last - first) * 8)
    for i in range(last - first):
        entry, = struct.unpack_from('<Q', data, i * 8)
        rows.append((first + i, bool(entry >> 63 & 1), bool(entry >> 61 & 1)))
    return rows


def strict_pages(pid, binary):
    elf = Elf(binary)
    base = load_base(pid, binary)
    sections = {name: (s[3], s[3] + s[5]) for name, s in zip(elf.names, elf.sections) if s[5]}
    relocated = set()
    text = subprocess.check_output(['readelf', '-rW', binary], text=True)
    for line in text.splitlines():
        p = line.split()
        if len(p) >= 3 and len(p[0]) == 16 and p[2].startswith('R_X86_64_'):
            relocated.add(int(p[0], 16) // PAGE)
    report = {}
    for name in ('.tomokv_strict.bss', '.tomokv_strict.data', '.tomokv_strict.data.rel.ro',
                 '.tomokv_strict.init_array'):
        if name not in sections: continue
        lo, hi = sections[name]
        pages = pagemap(pid, base + lo, base + hi)
        resident = [pg for pg, present, _ in pages if present]
        written = [pg for pg, present, filed in pages if present and not filed]
        unrelocated_written = [pg for pg in written if (pg * PAGE - base) // PAGE not in relocated]
        report[name] = dict(whole_pages=len(pages), resident=len(resident), written=len(written),
                            written_without_relocation=len(unrelocated_written))
    return report


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
    p.add_argument('--reference', default=str(ROOT / 'build/strict6single/twobin/source/build/tomokv'))
    p.add_argument('--cores', default='0-7'); p.add_argument('--port', type=int, default=22700)
    a = p.parse_args()
    out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    # Stage both executables as hard links at paths of equal length: the server's allocations
    # depend on its executable path (realpath of /proc/self/exe and friends), not on the image.
    staged = {}
    for label, source in (('single', Path(a.binary)), ('twoexe', Path(a.reference)),
                          ('twoexe-strict', Path(str(a.reference) + '-strict'))):
        name = 'tomokv-strict' if label.endswith('-strict') else 'tomokv'
        target = out / 'images' / label.split('-')[0] / name
        target.parent.mkdir(parents=True, exist_ok=True)
        if target.exists(): target.unlink()
        os.link(source.resolve(), target)
        staged[label] = target
    binary, ref, ref_strict = staged['single'], staged['twoexe'], staged['twoexe-strict']
    common = ['--shards', 16, '--read-local', 0, '--key-lb', 0, '--client-lb', 0, '--flip-auto', 0, '--save', '']
    rows = []
    for config, args in (('default-2s', ['--thread-mode', '2s', '--ratio', '6:2']),
                         ('default-1s', ['--thread-mode', '1s', '--atomic', 1])):
        measured = {}
        for label, image in (('single', binary), ('two-executable', ref)):
            with server(image, [*common, *args], a.cores, a.port, out / config / label) as proc:
                assert not children(proc.pid)
                measured[label] = dict(threads=threads(proc.pid), allocated=allocated(a.port))
                if label == 'single':
                    c = _lib.Conn('127.0.0.1', a.port)
                    assert 'tomokv_engine' not in _lib.info(c, 'server'); c.close()
                    measured[label]['strict_pages'] = strict_pages(proc.pid, str(image))
        single, two = measured['single'], measured['two-executable']
        bss = single['strict_pages']['.tomokv_strict.bss']
        data = single['strict_pages']['.tomokv_strict.data']
        threads_equal = same_threads(single['threads'], two['threads'], binary, ref)
        ok = threads_equal and bss['resident'] == 0 and data['written_without_relocation'] == 0
        row = dict(configuration=config, status='PASS' if ok else 'FAIL',
                   threads=len(single['threads']), threads_equal=threads_equal,
                   thread_names=dict(single=single['threads'], two_executable=two['threads']),
                   allocator_allocated=dict(single=single['allocated'], two_executable=two['allocated']),
                   strict_engine_pages=single['strict_pages'])
        rows.append(row); print(row['status'], config, json.dumps(row), flush=True)
    # Allocations: alternating boots, one INFO memory on a fresh connection one second after ready
    # (allocator_allocated moves with background activity, so the boots are paired and repeated).
    pairs = []
    for rep in range(3):
        pair = {}
        for label, image in (('single', binary), ('two-executable', ref)):
            with server(image, [*common, '--thread-mode', '2s', '--ratio', '6:2'], a.cores, a.port,
                        out / 'allocations' / f'{label}-{rep}') as proc:
                c = _lib.Conn('127.0.0.1', a.port)
                pair[label] = int(_lib.info(c, 'memory')['allocator_allocated']); c.close()
        pairs.append(pair)
    equal = sum(p['single'] == p['two-executable'] for p in pairs)
    row = dict(configuration='allocations-default-2s', status='PASS', pairs=pairs, equal_pairs=equal,
               note='supporting evidence: allocator_allocated sampled once per boot; values move with timing')
    rows.append(row); print(row['status'], row['configuration'], json.dumps(row), flush=True)
    config, args = 'strict-1s', ['--thread-mode', '1s', '--atomic', 1, '--strict-order', 1]
    measured = {}
    for label, image in (('single', binary), ('two-executable-strict', ref_strict)):
        with server(image, [*common, *args], a.cores, a.port, out / config / label) as proc:
            assert not children(proc.pid)
            c = _lib.Conn('127.0.0.1', a.port); info = _lib.info(c, 'server'); c.close()
            assert info.get('strict_order') == '1'
            measured[label] = dict(threads=threads(proc.pid), allocated=allocated(a.port),
                                   engine=info.get('tomokv_engine') or info.get('tomokv_executable'))
    single, two = measured['single'], measured['two-executable-strict']
    threads_equal = same_threads(single['threads'], two['threads'], binary, ref_strict)
    ok = threads_equal and single['engine'] == 'strict'
    row = dict(configuration=config, status='PASS' if ok else 'FAIL', threads=len(single['threads']),
               threads_equal=threads_equal,
               thread_names=dict(single=single['threads'], two_executable_strict=two['threads']),
               allocator_allocated=dict(single=single['allocated'], two_executable_strict=two['allocated']),
               default_engine_residue_bytes=single['allocated'][0] - two['allocated'][0])
    rows.append(row); print(row['status'], config, json.dumps(row), flush=True)
    (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    return 0 if all(r['status'] == 'PASS' for r in rows) else 1


if __name__ == '__main__':
    raise SystemExit(main())
