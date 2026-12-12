#!/usr/bin/env python3
"""splitout I-3: COMMAND wire, INFO schema and CONFIG against the pre-split default build.

All twenty session-order configurations (tests/strict_order_lane.py CONFIGS, strict order off):
the sixteen fused ones boot the candidate tomokv, the four split ones boot the candidate
tomokv-split; PRE is the pre-split default executable (504a9967e1) in the same configuration.
Required: the COMMAND reply is byte-identical; CONFIG GET * is identical; INFO keeps every field
in the same order except the FLIP/split fields the default build compiles out (the FLIP maneuver
counters, the LB FLIP spreads and the split drain statistics), which must be absent from tomokv
(listed per configuration) and all present in tomokv-split; the fused FLIP witnesses stay; stable INFO values
are unchanged. Every server is LC_ALL=C, pinned, and stopped by its own PID (tests/rlhash_lane).

  python3 tests/splitout_wire_identity.py --pre PRE --post TOMOKV --post-split TOMOKV_SPLIT \
      --output DIR [--cores 0-7] [--port 22200]
"""
import argparse
import json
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
# 6a7196c488 (bugs9): documented full-window waiver and ordered capacity retry.
ADDED = {'atomic_window_over': '6a7196c488', 'io_capacity_waits': '6a7196c488'}
ADDED_AFTER = 'atomic_window_stalls'
FLIPCTL_PREFIX = 'flipctl_'  # the live controller report (tomokv-split); tomokv keeps the fused form


def require_info_order(before, after, removed):
    kept = [key for key in before if key not in removed]
    assert kept.count(ADDED_AFTER) == 1, 'frozen INFO lost the approved addition anchor'
    anchor = kept.index(ADDED_AFTER) + 1
    expected = kept[:anchor] + list(ADDED) + kept[anchor:]
    assert after == expected, 'INFO schema/order changed beyond 6a7196c488 additions'
    return kept


def exception_controls():
    before = ['first', ADDED_AFTER, 'last']
    good = ['first', ADDED_AFTER, *ADDED, 'last']
    require_info_order(before, good, [])
    bad = [good[:-1], good + ['undocumented'],
           ['first', ADDED_AFTER, *reversed(ADDED), 'last'],
           ['first', *ADDED, ADDED_AFTER, 'last'],
           [ADDED_AFTER, *ADDED, 'first', 'last']]
    for after in bad:
        try:
            require_info_order(before, after, [])
        except AssertionError:
            continue
        raise AssertionError('INFO schema negative control survived: ' + repr(after))
    print('PASS I-3 approved-addition controls: five undocumented schema changes rejected')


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
            stable = [k for k in kept if k.startswith(('read_local_', 'redis_version', 'tomokv_version'))]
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
