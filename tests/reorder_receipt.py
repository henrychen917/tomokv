#!/usr/bin/env python3
"""Current-tree FIFO behaviour twin and strict off-path instruction receipt.

This proves the candidate's ordinary bodies are identical in its FIFO twin,
including missing-symbol and operand-mutation controls. It does not re-create
the historical pre-R7 binary or prove the cost of introducing R7 from scratch.
No server is executed. PAD kind A: FIFO behaviour, candidate size and layout.
"""
import argparse
import copy
import json
from pathlib import Path
import subprocess
import sys

import reorder_noop as audit
import r7shadow_noop
from r7shadow_pad import twin


def controls(binary, output, inventory):
    if inventory in r7shadow_noop.NAMED_INVENTORIES:
        return v11_controls(binary, output, inventory)
    # Each later inventory keeps every earlier one's bodies and controls: paper1 = wave15 + delta.
    flipfix7 = inventory in ('flipfix7', 'wave15', 'paper1')
    wave15 = inventory in ('wave15', 'paper1')
    paper1 = inventory == 'paper1'
    def check_inventory(candidate):
        r7shadow_noop.exec1s_inventory(candidate, snapshot_capped=True, wave14=True,
                                      flipfix7=flipfix7, wave15=wave15, paper1=paper1)
    # These are disposable parsed instruction images, never executable mutants.
    post = copy.copy(binary)
    post.groups = copy.deepcopy(binary.groups)
    missing = [name for name in post.groups if '::flush_ready<' in name]
    assert missing, 'missing-symbol control must remove real symbols'
    for name in missing: del post.groups[name]
    try:
        audit.compare(binary, post, output)
    except ValueError as error:
        assert 'missing policy symbol' in str(error), str(error)
    else:
        raise AssertionError('missing-symbol negative control passed')
    post.groups = copy.deepcopy(binary.groups)
    check_inventory(post)
    # LAT-HIST-1 adds an outlined fused executor, not permission to lose a body.
    del post.groups['bool tomo::ExLoopT<true>::execute<true, false>(tomo::Task const&)']
    try:
        check_inventory(post)
    except AssertionError as error:
        assert inventory + ' named inventory differs' in str(error), str(error)
    else:
        raise AssertionError('missing latencyfix outlined-body control passed')
    post.groups = copy.deepcopy(binary.groups)
    del post.groups['unsigned int tomo::ExLoopT<true>::fused_owner_turn<false>()']
    try:
        check_inventory(post)
    except AssertionError as error:
        assert inventory + ' named inventory differs' in str(error), str(error)
    else:
        raise AssertionError('missing exec1s owner-turn control passed')
    capped = [name for name in binary.groups if '::ThreadCtx::drain_tasks_capped<' in name or
              '::ThreadCtx::drain_tasks_unmasked_capped<' in name]
    assert len(capped) == 8, 'both snapshot drain variants in both modes/namespaces required'
    for name in capped:
        post.groups = copy.deepcopy(binary.groups)
        del post.groups[name]
        try:
            check_inventory(post)
        except AssertionError as error:
            assert inventory + ' named inventory differs' in str(error), str(error)
        else:
            raise AssertionError('missing capped snapshot drain control passed: ' + name)
    if flipfix7:
        post.groups = copy.deepcopy(binary.groups)
        del post.groups[r7shadow_noop.FLIPFIX7_CALLBACK]
        try:
            check_inventory(post)
        except AssertionError as error:
            assert inventory + ' named inventory differs' in str(error), str(error)
        else:
            raise AssertionError('missing flipfix7 DB0 callback control passed')
        post.groups = copy.deepcopy(binary.groups)
        post.groups[r7shadow_noop.FLIPFIX7_CALLBACK][0]['encodings'][0] += ' ff'
        rows = audit.compare(binary, post, output)
        assert any(not row['equal'] and row['name'] == r7shadow_noop.FLIPFIX7_CALLBACK
                   for row in rows), 'changed flipfix7 DB0 callback opcode control passed'
    # The added DB0 scan is a required production body, never an allowance. storefix5's
    # shared SCAN visitor adds its cold split and the same pair in the normal namespace.
    prefixes = ('unsigned long tomo_db0::FlatStore::scan<tomo_db0::xshard_execute(',)
    if wave15:
        prefixes += ('unsigned long tomo::FlatStore::scan<tomo::xshard_execute(',)
    scans = [name for name in binary.groups if name.startswith(prefixes)]
    assert len(scans) == (4 if wave15 else 1), scans
    for scan in scans:
        post.groups = copy.deepcopy(binary.groups)
        del post.groups[scan]
        try:
            check_inventory(post)
        except AssertionError as error:
            assert inventory + ' named inventory differs' in str(error), str(error)
        else:
            raise AssertionError('missing wave14/storefix5 scan control passed: ' + scan)
    if wave15:
        # Every wave15 addition is required: drop each and the strict inventory must fail.
        for name in sorted(set(r7shadow_noop.wave15_added_bodies(binary))):
            post.groups = copy.deepcopy(binary.groups)
            del post.groups[name]
            try:
                check_inventory(post)
            except AssertionError as error:
                assert inventory + ' named inventory differs' in str(error), str(error)
            else:
                raise AssertionError('missing wave15 body control passed: ' + name)
    if paper1:
        # Every paper1 addition is required as exactly one clone: drop it, or give it a second
        # clone, and the strict inventory must fail.
        added = sorted(set(r7shadow_noop.paper1_added_bodies(binary)))
        assert added, 'paper1 must add at least one named body over wave15'
        for name in added:
            for mutation in ('missing', 'extra'):
                post.groups = copy.deepcopy(binary.groups)
                if mutation == 'missing':
                    del post.groups[name]
                else:
                    post.groups[name].append(copy.deepcopy(post.groups[name][0]))
                try:
                    check_inventory(post)
                except AssertionError as error:
                    assert 'paper1 named inventory differs' in str(error), str(error)
                else:
                    raise AssertionError(f'{mutation} paper1 body control passed: {name}')
        print(f'PASS paper1 added bodies ({len(added)}): a missing or an extra clone of each '
              'fails the strict inventory')
    post.groups = copy.deepcopy(binary.groups)
    r7shadow_noop.splitlocal_inventory(post, ('tomo', 'tomo_db0'), overlap_removed=True, fliplisten=True, latencyfix=True,
                                       wave15=wave15)
    del post.groups['tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<false, 32u, true>(tomo::Client*)']
    try:
        r7shadow_noop.splitlocal_inventory(post, ('tomo', 'tomo_db0'), overlap_removed=True, fliplisten=True, latencyfix=True,
                                           wave15=wave15)
    except AssertionError as error:
        assert 'missing split-local parser bodies' in str(error), str(error)
    else:
        raise AssertionError('missing split-local parser control passed')
    post.groups = copy.deepcopy(binary.groups)
    r7shadow_noop.fliplisten_inventory(post, ('tomo', 'tomo_db0'))
    extra = next(name for name in post.groups if name.startswith(
        'tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<true, 32u, false>')
        and '[clone .isra.0]' in name)
    post.groups[extra].pop()
    try:
        r7shadow_noop.fliplisten_inventory(post, ('tomo', 'tomo_db0'))
    except AssertionError as error:
        assert 'missing fliplisten parser body' in str(error), str(error)
    else:
        raise AssertionError('missing fliplisten clone control passed')
    post.groups = copy.deepcopy(binary.groups)
    r7shadow_noop.execfair_inventory(post, ('tomo', 'tomo_db0'), latencyfix=True, execindex=True)
    callback = next(name for name in post.groups if name.startswith('tomo::ExLoopT<')
                    and '::execute<' in name and '::{lambda(void*, tomo::MultiOwnerRetryNode&)#1}::_FUN(' in name)
    del post.groups[callback]
    try:
        r7shadow_noop.execfair_inventory(post, ('tomo', 'tomo_db0'), latencyfix=True, execindex=True)
    except AssertionError as error:
        assert 'missing execfair promotion callback' in str(error), str(error)
    else:
        raise AssertionError('missing execfair promotion callback control passed')
    post.groups = copy.deepcopy(binary.groups)
    storefix5 = wave15
    scans = r7shadow_noop.notifycompat_inventory(post, storefix5=storefix5)
    for scan in scans:
        post.groups = copy.deepcopy(binary.groups)
        del post.groups[scan]
        try:
            r7shadow_noop.notifycompat_inventory(post, storefix5=storefix5)
        except AssertionError as error:
            assert 'missing notifycompat scatter scan' in str(error), str(error)
        else:
            raise AssertionError('missing notifycompat scatter scan control passed: ' + scan)
    post.groups = copy.deepcopy(binary.groups)
    name = next(n for n in post.groups if audit.category(n) == 'commands')
    post.groups[name][0]['encodings'][0] += ' ff'
    rows = audit.compare(binary, post, output)
    assert any(not row['equal'] and row['name'] == name for row in rows), 'changed-opcode negative control passed'
    print('PASS missing policy symbol, missing split-local parser, missing fliplisten clone, missing execfair callback, missing notifycompat scan and changed opcode fail strict identity')


def v11_controls(binary, output, inventory="v11"):
    """Check every emitted name in the selected release inventory.

    This includes parsers, listener variants, owner turns, capped drains,
    promotion callbacks, scans and outlined command/execute bodies. The old
    split-local lifecycle has no emitted body to remove; fused parsers retain
    the local-read proof. All historical controls above remain selectable.
    """
    r7shadow_noop.v11_inventory(binary, inventory)
    post = copy.copy(binary)
    names = [name for name in binary.groups if audit.category(name)]
    for name in names:
        for mutation in ('missing', 'extra'):
            post.groups = dict(binary.groups)
            if mutation == 'missing':
                del post.groups[name]
            else:
                post.groups[name] = binary.groups[name] + [binary.groups[name][0]]
            try:
                r7shadow_noop.v11_inventory(post, inventory)
            except AssertionError as error:
                assert inventory + ' named inventory differs' in str(error), str(error)
            else:
                raise AssertionError(f'{mutation} {inventory} body control survived: {name}')
    post.groups = {name: bodies for name, bodies in binary.groups.items() if '::flush_ready<' not in name}
    try:
        audit.compare(binary, post, output)
    except ValueError as error:
        assert 'missing policy symbol' in str(error), str(error)
    else:
        raise AssertionError('missing-policy control survived')
    # Preserve opcode/operand sensitivity in every compared family, not just SET.
    for category in sorted({audit.category(name) for name in names}):
        name = next(name for name in names if audit.category(name) == category)
        post.groups = dict(binary.groups)
        post.groups[name] = copy.deepcopy(binary.groups[name])
        post.groups[name][0]['encodings'][0] += ' ff'
        rows = audit.compare(binary, post, output)
        assert any(not row['equal'] and row['name'] == name for row in rows), category
    post.groups = dict(binary.groups)
    name = next(name for name in names if '::fused_owner_turn<false>' in name)
    post.groups[name] = copy.deepcopy(binary.groups[name])
    post.groups[name][0]['ins'].append('call <tomo::ExLoopT<true>::held_service()>')
    try:
        r7shadow_noop.v11_inventory(post, inventory)
    except AssertionError as error:
        assert 'reorder policy reachable' in str(error), str(error)
    else:
        raise AssertionError('ordinary-to-held policy edge control survived')
    print(f'PASS {inventory} controls: missing/extra clone for all {len(names)} names; '
          'missing policy; opcode changes in every family; ordinary-to-held policy edge')


def engagement(binary, output):
    output.mkdir(parents=True, exist_ok=True)
    def run(path, expected):
        result = subprocess.run([str(path.resolve()), expected, 'shadow'],
                                text=True, capture_output=True, timeout=120)
        (output / f'{path.name}-{expected}.log').write_text(result.stdout + result.stderr)
        return result
    result = run(binary, 'on')
    assert result.returncode == 0, result.stdout + result.stderr
    pad = output / 'fifo-twin'
    receipt = twin(binary, pad, scope='fifo')
    (output / 'twin.json').write_text(json.dumps(receipt, indent=2) + '\n')
    result = run(pad, 'off')
    assert result.returncode == 0, result.stdout + result.stderr
    result = run(pad, 'on')
    assert result.returncode == 1 and 'binary capability differs from expected arm' in result.stderr, result
    print(f'PASS {binary}: production held admission, FIFO control, disabled capability rejected')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--engagement', action='store_true')
    parser.add_argument('--inventory', choices=('wave14', 'flipfix7', 'wave15', 'paper1', *r7shadow_noop.NAMED_INVENTORIES), default='v121')
    args = parser.parse_args()
    if args.engagement:
        engagement(args.binary, args.output)
        raise SystemExit(0)
    args.output.mkdir(parents=True, exist_ok=True)
    pad = args.output / 'fifo-twin'
    receipt = twin(args.binary, pad, scope='fifo')
    (args.output / 'twin.json').write_text(json.dumps(receipt, indent=2) + '\n')
    subprocess.run([sys.executable, str(Path(__file__).with_name('r7shadow_noop.py')),
                    str(pad), str(args.binary), str(args.output / 'identity'),
                    '--inventory', args.inventory], check=True)
    negative = args.output / 'negative'
    negative.mkdir(exist_ok=True)
    binary = audit.Binary(args.binary, negative, literal_pools=True)
    r7shadow_noop.off_roles(binary, shared=args.inventory in r7shadow_noop.NAMED_INVENTORIES)
    controls(binary, negative, args.inventory)
