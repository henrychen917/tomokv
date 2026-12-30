#!/usr/bin/env python3
"""splitout I-3: COMMAND wire, INFO schema and CONFIG against the pre-split default build.

All twenty session-order configurations (tests/strict_order_lane.py CONFIGS, strict order off):
the sixteen fused ones boot the candidate tomokv, the four split ones boot the candidate
tomokv-split; PRE is the pre-split default executable (504a9967e1) in the same configuration.
COMMAND and CONFIG GET * must be byte-identical. INFO must retain its field order apart from
the documented Server and Stats additions and the FLIP/split fields compiled out of tomokv. Those
fields stay in tomokv-split. The fused FLIP witnesses stay in both. Require the exact product
version transition and preserve all other stable INFO values. Each server runs with LC_ALL=C,
pinned and stopped by its own PID.

  python3 tests/splitout_wire_identity.py --pre PRE --post TOMOKV --post-split TOMOKV_SPLIT \
      --output DIR [--cores 0-7] [--port 22200]
"""
import argparse
import json
import re
from pathlib import Path
import _lib
from read_local_hash import WireFile
from rlhash_lane import boot
from strict_order_lane import CONFIGS, config

# INFO fields that only split mode or FLIP use: compiled out of tomokv, kept by tomokv-split.
# The fused boot's FLIP witnesses (flip_auto:0, flip_fingerprint_window:0, flip_available:0,
# flip_unavailable_reason and the "unavailable" Flipctl section) stay: the harness reads them.
REMOVED = ['io_threads', 'ex_threads', 'flip_target_io', 'flip_target_ex', 'flip_unit_threads',
           'flip_bucket_min', 'flip_bucket_max', 'flip_client_min', 'flip_client_max',
           'flip_last_transfers', 'flip_in_progress', 'flip_completed', 'flip_refused',
           'flip_clients_transferred', 'flip_conservation_checks', 'flip_conservation_violations',
           'flip_skipped_blocked', 'flip_refused_blocked', 'flip_skipped_tls', 'flip_refused_tls',
           'flip_skipped_output', 'flip_refused_output', 'flip_late_output', 'flip_output_transferred',
           'flip_session_clients_transferred', 'flip_refused_s2', 'flip_refused_close',
           'split_drains_bounded', 'split_drain_max_tasks',
           'lb_flip_bucket_weight_spread_before', 'lb_flip_bucket_weight_spread_after',
           'lb_flip_client_weight_spread_before', 'lb_flip_client_weight_spread_after',
           'lb_flip_bucket_bytes_spread_before', 'lb_flip_bucket_bytes_spread_after']
# Both the public 1.1.7 and pre-split fixtures predate these two Stats changes.
# Each tuple is the exact sequence immediately following the named field.
INFO_ADDITIONS = {
    'word_publish_unaligned': ('fused_drain_budget_hits', 'fused_drain_max_us',
                               'fused_drain_batches', 'fused_drain_capped_batches'),
    'atomic_window_stalls': ('io_capacity_waits',),
    'tls_empty_drain_guards': ('atomic_group_claimed_writes',),
}
# B4 follows the variable T0 ring inventory, immediately before shard zero.
PLACEMENT = ('placement_seed_id', 'placement_shards')
ADDED = {key: '814bd2d906' for key in INFO_ADDITIONS['word_publish_unaligned']}
ADDED.update({key: '6a7196c488' for key in INFO_ADDITIONS['atomic_window_stalls']})
ADDED.update({key: '643b132e75' for key in INFO_ADDITIONS['tls_empty_drain_guards']})
ADDED.update({key: '90b5eeea62' for key in PLACEMENT})
FLIPCTL_PREFIX = 'flipctl_'  # the live controller report (tomokv-split); tomokv keeps the fused form


def require_info_order(before, after, removed):
    kept = [key for key in before if key not in removed]
    assert not set(ADDED).intersection(kept), 'frozen INFO already contains an approved addition'
    expected = kept.copy()
    for anchor, fields in INFO_ADDITIONS.items():
        assert kept.count(anchor) == 1, ('frozen INFO lost its unique anchor', anchor)
        index = expected.index(anchor) + 1
        expected[index:index] = fields
    assert kept.count('embed_budget_shard_0') == 1, 'missing B4 boundary'
    i = expected.index('embed_budget_shard_0')
    expected[i:i] = PLACEMENT
    assert after == expected, 'INFO schema/order changed beyond approved additions'
    return kept


def require_placement(before, after):
    assert re.fullmatch(r'(mix64|siphash)-[0-9a-f]{16}', after['placement_seed_id'])
    assert after['placement_shards'] == before['shards'], 'B4 placement shard count'


def require_version(before, after):
    assert before['tomokv_version'] == '1.2-cpp', 'wrong pre-split version'
    assert after['tomokv_version'] == '1.3-cpp', 'wrong release version'


def exception_controls():
    before = ['first', *INFO_ADDITIONS, 'embed_budget_shard_0', 'last']
    good = ['first']
    for anchor, fields in INFO_ADDITIONS.items():
        good.extend((anchor, *fields))
    good.extend((*PLACEMENT, 'embed_budget_shard_0', 'last'))
    require_info_order(before, good, [])
    bad = [good[:-1], good + ['undocumented']]
    for key in ADDED:
        i = good.index(key)
        bad.append(good[:i] + good[i + 1:])
        bad.append(good[:i] + [key] + good[i:])
        bad.append(good[:i - 1] + [key, good[i - 1]] + good[i + 1:])
    for after in bad:
        try:
            require_info_order(before, after, [])
        except AssertionError:
            continue
        raise AssertionError('INFO schema negative control survived: ' + repr(after))
    print(f'PASS I-3 approved-addition controls: {len(bad)} undocumented schema changes rejected')


def capture(binary, out, a, cfg):
    with boot(binary, a.port, a.cores, out, **cfg, extra=['--strict-order', '0', '--databases', '1']):
        c = _lib.Conn('127.0.0.1', a.port)
        c.file = WireFile(c.file)
        c.must('COMMAND')
        wire = bytes(c.file.bytes)
        (out / 'command.resp').write_bytes(wire)
        info = c.must('INFO', 'all').decode()
        (out / 'info.txt').write_text(info)
        rows = [line.split(':', 1) for line in info.splitlines() if line and not line.startswith('#')]
        keys = [k for k, v in rows]
        values = dict(rows)
        pairs = c.must('CONFIG', 'GET', '*')
        config_values = dict(zip(pairs[::2], pairs[1::2]))
        (out / 'config.json').write_text(json.dumps({k.decode(): v.decode() for k, v in config_values.items()},
                                                    indent=2))
        c.close()
        return wire, keys, values, config_values


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--pre', required=True)
    p.add_argument('--post', required=True)
    p.add_argument('--post-split', required=True)
    p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-7')
    p.add_argument('--port', type=int, default=22200)
    a = p.parse_args()
    exception_controls()
    out = Path(a.output).resolve()
    out.mkdir(parents=True, exist_ok=True)
    results, failed = [], 0
    for name in CONFIGS:
        cfg = config(name)
        split = cfg['mode'] == '2s'
        post_binary = a.post_split if split else a.post
        try:
            before = capture(a.pre, out / (name + '-pre'), a, cfg)
            after = capture(post_binary, out / (name + '-post'), a, cfg)
            assert before[0] == after[0], ('COMMAND changed', name)
            assert before[3] == after[3], ('CONFIG changed', name)
            removed = [k for k in before[1] if k not in after[1]]
            added = [k for k in after[1] if k not in before[1]]
            assert sorted(added) == sorted(ADDED), ('INFO additions differ from approved set', name, added)
            expected = [k for k in before[1] if k in REMOVED]
            if split:
                assert not removed, ('tomokv-split lost INFO fields', name, removed)
            else:
                assert removed == expected, ('INFO removals differ from the split/FLIP set', name,
                                             sorted(set(removed) ^ set(expected)))
            kept = require_info_order(before[1], after[1], removed)
            require_version(before[2], after[2])
            require_placement(before[2], after[2])
            stable = [k for k in kept if k.startswith(('read_local_', 'redis_version'))]
            stable += [k for k in ('thread_mode', 'fused_threads', 'shards', 'arch_bits', 'multiplexing_api',
                                   'atomic', 'reorder', 'read_local', 'allocator', 'io_threads', 'ex_threads')
                       if k in kept]
            changed = [k for k in stable if before[2][k] != after[2][k]]
            assert not changed, ('stable INFO value changed', name, changed)
            row = dict(configuration=name, status='PASS', binary='tomokv-split' if split else 'tomokv',
                       COMMAND_bytes=len(before[0]), INFO_fields_pre=len(before[1]),
                       INFO_fields_post=len(after[1]), removed_fields=removed, added_fields=ADDED, stable_fields=stable,
                       runtime_value_differences={k: [before[2][k], after[2][k]] for k in kept
                                                  if before[2][k] != after[2][k]})
        except Exception as error:
            failed += 1
            row = dict(configuration=name, status='FAIL', error=repr(error))
        results.append(row)
        print(row['status'], name, row.get('binary', ''), 'removed INFO fields:',
              len(row.get('removed_fields', [])), flush=True)
    (out / 'identity.json').write_text(json.dumps(results, indent=2) + '\n')
    print(('FAIL' if failed else 'PASS'), f'I-3 splitout wire: {len(results) - failed}/{len(results)} configurations')
    return 1 if failed else 0


if __name__ == '__main__':
    raise SystemExit(main())
