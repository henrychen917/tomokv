#!/usr/bin/env python3
"""splitout I-2: default-build object layouts against the pre-split default build.

The default build compiles the FLIP-only members of Server, IoLoop and ThreadCtx (and the split
executors' drain statistics) out, replacing each run of them with inert padding of exactly the
same size, so every other member keeps its offset. This check reads both executables' DWARF
(gdb ptype /o) for the I-2 types and IoLoop in both database images and requires: the same total
size except the documented additions; every PRE member at the same offset and size in POST,
except the documented FLIP/split
members, whose byte ranges POST covers with a *_storage_ padding member at the same offset. Every
layout difference is listed in the JSON receipt. No server is started.

  python3 tests/splitout_layout.py --pre PRE --post POST --output DIR
"""
import argparse
import json
from pathlib import Path
import re
import subprocess

TYPES = ['Op', 'Client', 'ThreadCtx', 'Shard', 'FlatStore', 'AtomicEntry', 'Config',
         'ExLoopT<false>', 'ExLoopT<true>', 'Server', 'IoLoop']
NAMESPACES = ['tomo', 'tomo_db0']
# 6a7196c488 (bugs9): ordered retry of capacity-refused frames.
ADDED = {'IoLoop': [(15992, 80, 'capacity_waiters_'), (16072, 8, 'capacity_refused_')]}
# 814bd2d906 appends one worker-state pointer in existing Server tail padding.
# The single-database Server omits database-specific state earlier in the class.
DRAIN_POINTER = {'tomo': 743368, 'tomo_db0': 743048}
# 2e58af2b62 appends one cache-aligned flag per physical shard. Both the
# DWARF check here and the independent sizeof check require these exact sizes.
SERVER_SIZES = {'tomo': (743424, 743680), 'tomo_db0': (743104, 743360)}
SIZE_DELTAS = {'IoLoop': (15992, 16080)}
# 82059a9f63 (rel123tix): Op's read cut is a full 64-bit stamp. Its high word reuses the bytes of
# the frame-offset word, which no reader needs any more (CLIENT LIST keeps that offset with the
# command identity in ClientMeta). Same offset, same size, new name; nothing else in Op moves.
RENAMED = {'Op': {'rbuf_off': 'read_cut_hi'}}
RENAMED_COMMIT = '82059a9f63'
# Members compiled out of the default build (replaced by same-size padding), by type.
REMOVED = {
    'ThreadCtx': {'flip_fingerprint_'},
    'IoLoop': {'flip_client_', 'flip_op_id_', 'flip_epoch_local_', 'flip_prepare_epoch_',
               'flip_pubsub_rehome_epoch_', 'flip_close_pin_', 'flip_dropped_local_',
               'flip_held_output_', 'flip_stayers_', 'flip_borrow_releases_', 'flip_stay_epoch_',
               'flip_borrow_held_', 'flip_skip_epoch_', 'flip_skipped_local_'},
    'Server': {'flipctl_', 'flip_deadline_ns_', 'flip_target_io_', 'flip_target_ex_', 'flip_convert_',
               'flip_surviving_io_', 'flip_surviving_io_count_', 'flip_dropped_client_transfers_',
               'flip_client_plan_', 'flip_client_destinations_', 'flip_client_quota_',
               'flip_bucket_quota_', 'flip_shard_destination_', 'flip_incoming_clients_',
               'flip_source_clients_', 'flip_planned_client_transfers_', 'flip_planned_shard_transfers_',
               'flip_coordinator_', 'flip_failed_', 'debug_flip_stage_hold_us_', 'flip_error_mu_',
               'flip_error_', 'flip_completed_', 'flip_refused_', 'flip_clients_transferred_',
               'flip_active_transfers_', 'flip_last_transfers_', 'flip_bucket_weight_spread_before_',
               'flip_bucket_weight_spread_after_', 'flip_client_weight_spread_before_',
               'flip_client_weight_spread_after_', 'flip_bucket_bytes_spread_before_',
               'flip_bucket_bytes_spread_after_', 'flip_conservation_checks_',
               'flip_conservation_violations_', 'flip_session_clients_transferred_', 'flip_refused_s2_',
               'flip_refused_close_', 'flip_late_output_', 'flip_output_transferred_',
               'flip_skipped_class_', 'flip_refused_class_', 'split_drain_stats_'},
}


def top_level(text):
    """[(offset, size, name)] of a struct's direct members from gdb ptype /o output."""
    out, depth, pending = [], 0, None
    total = None
    for line in text.splitlines()[1:]:
        m = re.match(r'/\*\s*(\d+)(?::\s*\d+)?\s*\|\s*(\d+)\s*\*/(\s+)(.*)$', line)
        body = line[line.index('*/') + 2:] if '*/' in line[:40] else line
        stripped = body.strip()
        t = re.search(r'total size \(bytes\):\s*(\d+)', line)
        if t and depth == 0:
            total = int(t[1])
        if m and depth == 0:
            off, size, decl = int(m[1]), int(m[2]), m[4]
            if decl.endswith('{'):
                pending = (off, size)
                depth += 1
                continue
            name = re.findall(r'(\w+)(?:\[\d+\])*(?:\s*:\s*\d+)?;$', decl)
            out.append((off, size, name[0] if name else decl))
            continue
        if '{' in stripped and not stripped.startswith('/*'):
            depth += stripped.count('{')
        if '}' in stripped:
            depth -= stripped.count('}')
            if depth == 0 and pending:
                name = re.findall(r'}\s*(\w+)(?:\[\d+\])*;', stripped)
                out.append((pending[0], pending[1], name[0] if name else f'<anonymous@{pending[0]}>'))
                pending = None
    return out, total


def ptype(binary, qualified, out, label):
    text = subprocess.run(['gdb', '-batch', '-ex', 'set max-value-size unlimited', '-ex',
                           f'ptype /o {qualified}', str(binary)], text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=900).stdout
    (out / (label + '-' + re.sub(r'[^A-Za-z0-9]+', '_', qualified) + '.txt')).write_text(text)
    return top_level(text)


def compare(type_name, pre, post, namespace=None):
    (pre_members, pre_total), (post_members, post_total) = pre, post
    post_by_name = {name: (off, size) for off, size, name in post_members}
    removed = REMOVED.get(type_name.split('<')[0] if type_name.startswith('Rob') else type_name, set())
    renamed = RENAMED.get(type_name, {})
    problems, removed_rows, renamed_rows = [], [], []
    for off, size, name in pre_members:
        if name in renamed:
            new_name = renamed[name]
            if name in post_by_name:
                problems.append(f'{name}: documented as renamed to {new_name} but still present')
            elif post_by_name.get(new_name) != (off, size):
                problems.append(f'{name} @{off}+{size}: documented rename {new_name} is at '
                                f'{post_by_name.get(new_name)}')
            renamed_rows.append(dict(member=name, renamed=new_name, offset=off, size=size,
                                     commit=RENAMED_COMMIT))
            continue
        if name in removed:
            covering = [(o, s, n) for o, s, n in post_members if n.endswith('_storage_') and o <= off and
                        off + size <= o + s]
            if name in post_by_name:
                problems.append(f'{name}: documented as compiled out but still present')
            elif not covering:
                problems.append(f'{name} @{off}+{size}: no padding covers its bytes')
            removed_rows.append(dict(member=name, offset=off, size=size,
                                     padding=covering[0][2] if covering else None))
            continue
        if name not in post_by_name:
            problems.append(f'{name} @{off}+{size}: missing in POST')
        elif post_by_name[name] != (off, size):
            problems.append(f'{name}: PRE @{off}+{size}, POST @{post_by_name[name][0]}+{post_by_name[name][1]}')
    pre_names = {name for _, _, name in pre_members}
    pre_names |= {renamed[name] for name in renamed if name in pre_names}
    added = [dict(member=n, offset=o, size=s) for o, s, n in post_members if n not in pre_names]
    intentional = ADDED.get(type_name, [])
    commit = '6a7196c488' if intentional else None
    sizes = SIZE_DELTAS.get(type_name)
    if type_name == 'Server':
        sizes = SERVER_SIZES[namespace]
        intentional = [(DRAIN_POINTER[namespace], 8, 'fused_drain_budgets_'),
                       (sizes[0], 256, 'pending_pressure_')]
        commit = '814bd2d906,2e58af2b62'
    unexpected_added = [a for a in added if not a['member'].endswith('_storage_') and
                        (a['offset'], a['size'], a['member']) not in intentional]
    for entry in intentional:
        if entry not in post_members:
            problems.append(f'missing documented {commit} addition: {entry}')
    if unexpected_added:
        problems.append(f'unexpected POST members: {unexpected_added}')
    if (pre_total != post_total or sizes) and sizes != (pre_total, post_total):
        problems.append(f'total size PRE {pre_total} POST {post_total}')
    return dict(type=type_name, status='PASS' if not problems else 'FAIL', pre_size=pre_total,
                post_size=post_total, members=len(pre_members), compiled_out=removed_rows,
                renamed=renamed_rows, padding_added=added, approved_additions_commit=commit,
                problems=problems)


def exception_controls():
    """Documented additions never authorize missing fields, movement or extra state."""
    pre = ([(0, 8, 'existing_')], 15992)
    members = pre[0] + ADDED['IoLoop']
    assert compare('IoLoop', pre, (members, 16080))['status'] == 'PASS'
    mutations = [
        (members[:-1], 16080),
        (members + [(16080, 8, 'undocumented_')], 16080),
        (members, 16088),
        ([(8, 8, 'existing_')] + ADDED['IoLoop'], 16080),
    ]
    for index in (1, 2):
        offset, size, name = members[index]
        for replacement in ((offset + 8, size, name), (offset, size + 8, name)):
            changed = list(members)
            changed[index] = replacement
            mutations.append((changed, 16080))
    for changed in mutations:
        assert compare('IoLoop', pre, changed)['status'] == 'FAIL', changed
    for namespace, offset in DRAIN_POINTER.items():
        total = offset + 56
        before = ([(offset - 8, 8, 'strict_order_counters_')], total)
        drain = (offset, 8, 'fused_drain_budgets_')
        pressure = (total, 256, 'pending_pressure_')
        after = before[0] + [drain, pressure]
        size = total + 256
        assert compare('Server', before, (after, size), namespace)['status'] == 'PASS'
        for changed in ((before[0] + [pressure], size), (after, size + 64),
                        (before[0] + [(offset + 8, 8, drain[2]), pressure], size),
                        (before[0] + [(offset, 16, drain[2]), pressure], size),
                        (after[:-1], size), (after, total),
                        (after[:-1] + [(total - 1, 256, pressure[2])], size),
                        (after[:-1] + [(total, 255, pressure[2])], size),
                        (after + [(total, 1, 'undocumented_')], size)):
            assert compare('Server', before, changed, namespace)['status'] == 'FAIL', changed
    # The documented Op rename authorizes exactly one name at exactly the old bytes.
    op_pre = ([(16, 8, 'hash'), (24, 4, 'rbuf_off')], 384)
    op_good = ([(16, 8, 'hash'), (24, 4, 'read_cut_hi')], 384)
    assert compare('Op', op_pre, op_good)['status'] == 'PASS'
    for changed in (([(16, 8, 'hash'), (28, 4, 'read_cut_hi')], 384),      # moved
                    ([(16, 8, 'hash'), (24, 8, 'read_cut_hi')], 384),      # widened
                    ([(16, 8, 'hash'), (24, 4, 'rbuf_off'), (28, 4, 'read_cut_hi')], 384),
                    ([(16, 8, 'hash')], 384),                              # dropped
                    ([(16, 8, 'hash'), (24, 4, 'read_cut_hi')], 392)):     # Op grew
        assert compare('Op', op_pre, changed)['status'] == 'FAIL', changed
    assert compare('Client', ([(24, 4, 'rbuf_off')], 64),
                   ([(24, 4, 'read_cut_hi')], 64))['status'] == 'FAIL'  # other types: no rename
    print('PASS I-2 approved-addition controls: 32 undocumented layout mutations rejected')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--pre', required=True)
    p.add_argument('--post', required=True)
    p.add_argument('--output', required=True)
    a = p.parse_args()
    exception_controls()
    out = Path(a.output).resolve()
    out.mkdir(parents=True, exist_ok=True)
    rows = []
    for namespace in NAMESPACES:
        for type_name in TYPES:
            qualified = f'{namespace}::{type_name}'
            row = compare(type_name, ptype(a.pre, qualified, out, 'pre'),
                          ptype(a.post, qualified, out, 'post'), namespace)
            row['namespace'] = namespace
            rows.append(row)
            print(row['status'], qualified, row['pre_size'], '->', row['post_size'],
                  f"compiled out {len(row['compiled_out'])} members", flush=True)
    (out / 'layouts.json').write_text(json.dumps(rows, indent=2) + '\n')
    failed = [r for r in rows if r['status'] != 'PASS']
    print(('FAIL' if failed else 'PASS'), f'I-2 splitout layouts: {len(rows) - len(failed)}/{len(rows)}')
    return 1 if failed else 0


if __name__ == '__main__':
    raise SystemExit(main())
