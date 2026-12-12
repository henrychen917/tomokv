#!/usr/bin/env python3
"""Mandatory read-local-0 public 1.1.7 wire/schema identity receipt.

The committed fixture is captured from the frozen public tag, never from a
candidate. Dynamic INFO differences are retained. This is wire/schema identity,
not a claim of identical machine code; the latter has a separate objdump audit.
"""
import argparse
import base64
import hashlib
import gzip
import json
from pathlib import Path
import subprocess
from rlhash_identity import capture
from splitout_wire_identity import REMOVED as SPLITOUT_REMOVED

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / 'tests/fixtures/rl12-public117-wire.json.gz'
PUBLIC_TAG = 'v1.1.7'
# The only approved INFO schema additions since public 1.1.7 (bugs9, release notes "New INFO stats fields"):
# exactly these two keys, in this order, directly after this anchor key of INFO stats.
APPROVED_INFO_ANCHOR = 'atomic_window_stalls'
APPROVED_INFO_ADDITIONS = ['atomic_window_over', 'io_capacity_waits']


def pack(captured, port):
    wire, keys, values, config, debug = captured
    stable = [k for k in keys if k.startswith(('read_local_', 'redis_version', 'tomokv_version'))]
    stable += [k for k in ('thread_mode', 'io_threads', 'ex_threads', 'fused_threads', 'shards',
                           'arch_bits', 'multiplexing_api', 'atomic', 'reorder', 'read_local', 'allocator')
               if k in values]
    config=[x.decode() for x in config]
    # Port is supplied by the gate's isolated lease, not a product default.
    index=config.index('port')+1
    assert config[index]==str(port), ('CONFIG port differs from requested boot',config[index],port)
    config[index]='<leased-port>'
    return dict(command=base64.b64encode(wire).decode(), info_keys=keys, info_values=values,
                config=config, debug=debug.decode(), stable=stable)


def compare(before, after):
    assert before['command'] == after['command'], 'COMMAND wire changed'
    keys = before['info_keys']
    if after['info_values'].get('thread_mode') == '1s' and 'flip_completed' not in after['info_keys']:
        # splitout: tomokv compiles split mode and FLIP out; exactly these INFO fields go (the 2s
        # cells run tomokv-split, which keeps every field: tests/splitroute.py).
        keys = [k for k in keys if k not in SPLITOUT_REMOVED]
    assert keys.count(APPROVED_INFO_ANCHOR) == 1, 'frozen INFO schema lost its anchor key'
    assert not set(APPROVED_INFO_ADDITIONS) & set(keys), 'frozen INFO schema already holds an approved addition'
    anchor = keys.index(APPROVED_INFO_ANCHOR) + 1
    keys = keys[:anchor] + APPROVED_INFO_ADDITIONS + keys[anchor:]
    assert keys == after['info_keys'], 'INFO schema/order changed beyond the approved additions'
    assert before['debug'] == after['debug'], 'DEBUG RL-DRAIN changed at read-local 0'
    pairs = list(zip(after['config'][::2], after['config'][1::2]))
    assert pairs.count(('strict-order', '0')) == 1, 'strict-order must be the sole approved CONFIG addition'
    config = [x for pair in pairs if pair[0] != 'strict-order' for x in pair]
    assert before['config'] == config, 'CONFIG changed beyond strict-order 0'
    assert before['info_values']['tomokv_version'] == '1.1.7-cpp', 'wrong frozen public version'
    assert after['info_values']['tomokv_version'] == '1.2-cpp', 'wrong release version'
    for k in before['stable']:
        if k == 'tomokv_version':
            continue  # Exact release transition checked above; fixture stays frozen.
        assert before['info_values'][k] == after['info_values'][k], ('stable INFO changed', k)
    return {k: [v, after['info_values'][k]] for k, v in before['info_values'].items()
            if k in after['info_values'] and v != after['info_values'][k]}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', required=True)
    p.add_argument('--port', type=int, required=True); p.add_argument('--cores', default='0-7')
    p.add_argument('--capture-public', action='store_true', help='maintainer fixture generation only')
    a = p.parse_args(); out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    public = json.loads(gzip.decompress(FIXTURE.read_bytes())) if not a.capture_public else dict(cells={})
    rows = []
    for net in ('epoll', 'uring'):
        for mode in ('1s', '2s'):
            for databases in (1, 16):
                name = f'{net}-{mode}-rl0-db{databases}'
                sample = pack(capture(a.binary, a.port, a.cores, out/name, net, mode, databases),a.port)
                if a.capture_public:
                    public['cells'][name] = sample
                else:
                    differences = compare(public['cells'][name], sample)
                    row = dict(cell=name, status='PASS', command_bytes=len(base64.b64decode(sample['command'])),
                               info_fields=len(sample['info_keys']), dynamic_info_differences=differences)
                    rows.append(row); print(json.dumps(row), flush=True)
                    (out/'result.json').write_text(json.dumps(rows, indent=2)+'\n')
    if a.capture_public:
        public['source_commit'] = subprocess.check_output(['git', '-C', str(ROOT), 'rev-parse', PUBLIC_TAG+'^{commit}'], text=True).strip()
        public['source_tag'] = PUBLIC_TAG
        public['binary_sha256'] = hashlib.file_digest(open(a.binary, 'rb'), 'sha256').hexdigest()
        public['capture_logs'] = str(out)
        FIXTURE.write_bytes(gzip.compress((json.dumps(public, indent=2)+'\n').encode(), mtime=0))
        print('Captured frozen public baseline', public['source_commit'])
    return 0


if __name__ == '__main__': raise SystemExit(main())
