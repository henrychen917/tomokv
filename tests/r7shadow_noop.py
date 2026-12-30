#!/usr/bin/env python3
"""Strict R7-off witness, with linkage/caller proof for armed-only local clones.

The original audit compared pre-R7 maintainer against R7 (169 bodies). Comparing
R7 itself also sees two R7 ThreadCtx callbacks and two TU-local parser clones in
reorder.cc. Prove their armed-only provenance; keep the original byte normalizer
and every off-path occurrence, register, branch, immediate and layout operand.
"""
import argparse
import bisect
from collections import Counter
import json
from itertools import product
from pathlib import Path
import re
import sys

import reorder_noop as audit
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from lbstall_artifacts import Elf


def off_roles(binary, *, shared=False):
    elf = Elf(binary.path)
    owner, locals_ = '', set()
    for symbol in elf.symbols:
        if symbol['info'] & 15 == 4:
            owner = symbol['name']
        elif symbol['info'] & 15 == 2 and symbol['info'] >> 4 == 0 and owner == 'reorder.cc':
            locals_.add(symbol['value'])
    functions = {f['addr']: (name, f) for name, bodies in binary.groups.items() for f in bodies}
    starts = sorted(functions)
    callers = {a: set() for a in starts}
    for at, (_, asm) in binary.instructions.items():
        index = bisect.bisect_right(starts, at) - 1
        if index < 0: continue
        source = starts[index]
        if at >= source + functions[source][1]['size']: continue
        for ref in audit.REFERENCE.finditer(asm):
            target = int(ref[1], 16)
            if target in callers and target != source: callers[target].add(source)

    def armed(name):
        return ('::r7_' in name or '_reordered(' in name or
                '::fused_owner_turn<true>()' in name)

    def prove_local(at, visited):
        name = functions[at][0]
        if armed(name): return
        if at in visited: return
        if at not in locals_:
            raise AssertionError('excluded clone reachable from a non-R7 entry: ' + name)
        visited.add(at)
        for caller in callers[at]: prove_local(caller, visited)

    removed = []
    for name, bodies in list(binary.groups.items()):
        keep = []
        for body in bodies:
            if not audit.category(name):
                keep.append(body)
                continue
            reason = None
            ancestors = set()
            if armed(name): reason = 'explicit R7 specialization'
            elif body['addr'] in locals_:
                try:
                    prove_local(body['addr'], ancestors)
                except AssertionError:
                    if not shared:
                        raise
                    # 1.1 shares some local clones with ordinary callers. They
                    # must remain in the full byte/inventory proof, never be
                    # excluded merely because their STT_FILE is reorder.cc.
                else:
                    reason = 'STB_LOCAL in reorder.cc; all incoming paths local or armed'
            if reason:
                if audit.category(name):
                    removed.append(dict(name=name, address=hex(body['addr']), reason=reason,
                                        local_ancestors=[functions[x][0] for x in sorted(ancestors)]))
            else: keep.append(body)
        if keep: binary.groups[name] = keep
        else: del binary.groups[name]
    return removed


def splitlocal_inventory(binary, namespaces, *, overlap_removed=False, fliplisten=False, latencyfix=False,
                         wave15=False):
    """Require the extra physical parser bodies per runtime after splitlocal.

    Forwarding SplitLocal emits two parsers and four ordinary-parser clones.
    Their eight out-of-line closures become six after overlap removal.
    Historical inventories remain usable for frozen inputs. wave15 applies the
    exact WAVE15_PARSER_ARMS changes to the SplitLocal parsers' closure family.
    """
    for namespace in namespaces:
        for no_borrow in ('false', 'true'):
            parser = audit.canonical(f'{namespace}::IoLoop::parse_and_dispatch'
                                     f'<{no_borrow}, 32u, false, true>({namespace}::Client*)')
            direct = f'{namespace}::IoLoop::DispatchResult {parser}'
            family = {name for name in binary.groups if parser in name and audit.category(name)}
            conflicts = {name for name in family if name.startswith(
                f'{namespace}::Rob<64u>::read_local_owner_conflicts_before<')}
            fillers = {name for name in family if name.startswith(
                f'auto {parser}::{{lambda(auto:1&&)#1}}::operator()<')}
            ordinary = audit.canonical(f'{namespace}::IoLoop::DispatchResult {namespace}::IoLoop::'
                                       f'parse_and_dispatch<{no_borrow}, 32u, false, false>({namespace}::Client*)')
            clones = {ordinary + ' [clone .isra.0]' + suffix for suffix in ('', ' [clone .cold]')}
            conflict_count = 2 if overlap_removed else 3
            if latencyfix and namespace == "tomo": conflict_count += 1
            filler_count, extra = 1, set()
            if wave15:
                arms = f'{no_borrow}, 32u, true'
                assert parser == _parser(namespace, arms), parser
                if arms in WAVE15_PARSER_ARMS['conflicts'][namespace]:
                    conflict_count -= 1
                if arms in WAVE15_PARSER_ARMS['auto'][namespace]:
                    filler_count += 1
                    op = _parser_op_lambda(namespace, arms)
                    added = f'auto {parser}::{{lambda(auto:1&&)#1}}::operator()<{op}>({op}&&) const'
                    assert added in fillers, f'missing wave15 split-local closure: {added}'
                if arms in WAVE15_PARSER_ARMS['slice'][namespace]:
                    extra.add(f'{parser}::{{lambda({namespace}::Slice, unsigned int&)#1}}'
                              f'::operator()({namespace}::Slice, unsigned int&) const')
            assert (len(conflicts) == conflict_count and len(fillers) == filler_count and
                    family == {direct} | conflicts | fillers | extra and
                    all(len(binary.groups.get(name, ())) == 1 for name in family) and
                    all(len(binary.groups.get(name, ())) ==
                        (2 if fliplisten and no_borrow == 'true' else 1) for name in clones)), \
                f'missing split-local parser bodies: {namespace}, NoBorrow={no_borrow}'


def fliplisten_inventory(binary, namespaces):
    """Six additional physical parser bodies per runtime from the earlier listener implementation.

    Keep every instruction comparison; require each exact new closure and each
    extra clone. This is the isolated fliplisten POST's +6/+6 inventory, not a
    tolerance for arbitrary compiler drift in the integration.
    """
    normal = {'auto tomo::IoLoop::parse_and_dispatch<true, 32u, false>(tomo::Client*)::{lambda(auto:1&&)#1}::operator()<tomo::IoLoop::parse_and_dispatch<true, 32u, false>(tomo::Client*)::{lambda()#2}::operator()() const::{lambda(tomo::Op const&)#1}>(tomo::IoLoop::parse_and_dispatch<true, 32u, false>(tomo::Client*)::{lambda()#2}::operator()() const::{lambda(tomo::Op const&)#1}&&) const': 1,
 'auto tomo::IoLoop::parse_and_dispatch<true, 32u, false>(tomo::Client*)::{lambda(auto:1&&)#1}::operator()<tomo::IoLoop::parse_and_dispatch<true, 32u, false>(tomo::Client*)::{lambda(tomo::Op const&)#1}>(tomo::IoLoop::parse_and_dispatch<true, 32u, false>(tomo::Client*)::{lambda(tomo::Op const&)#1}&&) const': 1,
 'tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<true, 0u, false>(tomo::Client*) [clone .isra.0]': 3,
 'tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<true, 0u, false>(tomo::Client*) [clone .isra.0] [clone .cold]': 3,
 'tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<true, 32u, false>(tomo::Client*) [clone .isra.0]': 2,
 'tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<true, 32u, false>(tomo::Client*) [clone .isra.0] [clone .cold]': 2}
    for namespace in namespaces:
        expected = {name.replace('tomo::', namespace + '::'): count
                    for name, count in normal.items()}
        for name, count in expected.items():
            assert len(binary.groups.get(name, ())) == count, \
                f'missing fliplisten parser body: {namespace}: {name}'


def execfair_inventory(binary, namespaces, *, latencyfix=False, execindex=False):
    """Exactly three owner-local promotion callbacks, plus two with LAT-HIST-1.

    They are ordinary execute callbacks, not armed R7-only bodies. Keep each
    physical body in the strict byte comparison and reject a missing clone.
    """
    for namespace in namespaces:
        node = namespace + ('::MultiOwnerRetryNode&' if execindex else '::Task const&')
        expected = {
            f'{namespace}::ExLoopT<{fused}>::execute<false, {no_evict}>'
            f'({namespace}::Task const&)::{{lambda(void*, {node})#1}}'
            f'::_FUN(void*, {node})'
            for fused, no_evict in (('false', 'false'), ('true', 'false'), ('true', 'true'))
        }
        if latencyfix:
            expected |= {
                f'{namespace}::ExLoopT<true>::execute<true, {no_evict}>'
                f'({namespace}::Task const&)::{{lambda(void*, {node})#1}}'
                f'::_FUN(void*, {node})'
                for no_evict in ('false', 'true')
            }
        found = {name for name in binary.groups
                 if name.startswith(namespace + '::ExLoopT<') and '::execute<' in name
                 and '::{lambda(void*, ' + node + ')#1}::_FUN(' in name}
        assert found == expected and all(len(binary.groups[name]) == 1 for name in expected), \
            f'missing execfair promotion callback: {namespace}: expected={expected}, found={found}'


def notifycompat_inventory(binary, *, storefix5=False):
    """NO-A7 replaces one normal scan by two unique-key bodies: net +1/0.

    The DB0 hot/cold pair already exists on the headline. Require all four
    physical bodies, and the disappearance of the superseded normal scan.
    storefix5's shared SCAN visitor (wave 15) brings back exactly the normal
    namespace's scan pair (.constprop.0 and its cold split); require those two.
    """
    normal = 'void tomo::FlatStore::atomic_for_each_unique_key<tomo::FlatStore::atomic_for_each_side_key<tomo::xshard_execute(tomo::Task const&, tomo::Shard&, tomo::Op&, unsigned int)::{lambda(tomo::Slice)#1}>(unsigned long, tomo::xshard_execute(tomo::Task const&, tomo::Shard&, tomo::Op&, unsigned int)::{lambda(tomo::Slice)#1}&&)::{lambda(unsigned long, tomo::Slice)#1}>(tomo::xshard_execute(tomo::Task const&, tomo::Shard&, tomo::Op&, unsigned int)::{lambda(tomo::Slice)#1}&&) [clone .isra.0]'
    expected = {normal.replace('tomo::', namespace + '::') + suffix
                for namespace in ('tomo', 'tomo_db0')
                for suffix in ('', ' [clone .cold]')}
    found = {name for name in binary.groups if 'FlatStore::atomic_for_each_unique_key<' in name
             and 'xshard_execute(' in name and audit.category(name)}
    retired = {name for name in binary.groups if 'tomo::FlatStore::scan<' in name
               and 'tomo::xshard_execute(' in name and audit.category(name)}
    lam = _scan_lambda('tomo')
    storefix5_scan = (f'unsigned long tomo::FlatStore::scan<{lam}>(unsigned long, unsigned int, '
                      f'{lam}&&, bool) [clone .constprop.0]')
    allowed = {storefix5_scan, storefix5_scan + ' [clone .cold]'} if storefix5 else set()
    assert found == expected and all(len(binary.groups[name]) == 1 for name in expected) and \
        retired == allowed and all(len(binary.groups[name]) == 1 for name in retired), \
        f'missing notifycompat scatter scan: expected={expected}, found={found}, scans={retired}'
    return expected


def latencyfix_inventory(binary):
    """Require all 312 inherited bodies plus 14 newly outlined bodies by exact name.

    The manifest also pins physical clone counts. No historical body is removed,
    and compare() still checks every opcode, operand and literal in all 326.
    """
    path = Path(__file__).resolve().parents[1] / 'tests/fixtures/reorder-latency-inventory.json'
    expected = json.loads(path.read_text())
    actual = {name: len(bodies) for name, bodies in binary.groups.items() if audit.category(name)}
    assert actual == expected, 'latencyfix named inventory differs'
    return Counter({'tomo': 164, 'tomo_db0': 162})


def wave8_inventory(binary):
    """Latencyfix's 326 bodies with ten execindex callback signature changes.

    The explicit manifest is derived from the frozen latencyfix inventory by
    replacing only promotion callback arguments; no body or clone is dropped.
    """
    path = Path(__file__).resolve().parents[1] / 'tests/fixtures/reorder-inventory.json'
    expected = json.loads(path.read_text())
    actual = {name: len(bodies) for name, bodies in binary.groups.items() if audit.category(name)}
    assert actual == expected, 'wave8 named inventory differs'
    return Counter({'tomo': 164, 'tomo_db0': 162})


FLIPFIX7_CALLBACK = ('tomo_db0::xshard_execute(tomo_db0::Task const&, tomo_db0::Shard&, '
                     'tomo_db0::Op&, unsigned int)::{lambda(tomo_db0::KvObj*)#1}'
                     '::operator()(tomo_db0::KvObj*) const')


def _scan_lambda(ns):
    return (f'{ns}::xshard_execute({ns}::Task const&, {ns}::Shard&, {ns}::Op&, unsigned int)'
            f'::{{lambda({ns}::KvObj*)#1}}')


def _parser(ns, arms):
    return f'{ns}::IoLoop::parse_and_dispatch<{arms}>({ns}::Client*)'


def _parser_op_lambda(ns, arms):
    return _parser(ns, arms) + '::{lambda(' + ns + '::Op const&)#1}'


WAVE15_PARSER_ARMS = dict(
    # Every name below is exact; no wildcard admits a different clone.
    auto={'tomo': ('false, 32u, false', 'false, 32u, true', 'true, 32u, true'),
          'tomo_db0': ('false, 32u, false', 'false, 32u, true', 'true, 32u, true')},
    nested={'tomo': ('false, 32u, false',), 'tomo_db0': ()},
    slice={'tomo': ('false, 32u, false', 'true, 0u, false', 'true, 32u, false'),
           'tomo_db0': ('false, 32u, false', 'false, 32u, true', 'true, 32u, false', 'true, 32u, true')},
    conflicts={'tomo': ('false, 32u, false', 'false, 32u, true', 'true, 32u, false', 'true, 32u, true'),
               'tomo_db0': ('false, 32u, false', 'true, 32u, false')})


def wave15_inventory_delta(expected):
    """Wave 15's exact R7 named-inventory changes over flipfix7 (wave14 + one callback).

    Attributed against the frozen links: every bins/<lane>-post-* of the twelve lanes
    and the integration steps build/wave15/{merged-before-integration-fixes, aof-fixed,
    errorstats-first, integration-candidate-1, POST-1babe0d58a-final}. Only storefix5
    among the lanes changes this inventory; the rest come from integration commits
    0f9c40070f and 1babe0d58a. Every added body stays in the strict byte comparison;
    a missing or extra clone still fails.
    """
    for ns in ('tomo', 'tomo_db0'):
        lam = _scan_lambda(ns)
        # storefix5 SO5.3 (44f8ced805) and its shared SCAN visitor retirement guard: the
        # scan_home body becomes scan_visit plus its cold split, and the normal namespace
        # regains the scan clone pair DB0 already had (bins/storefix5-post-d661aa5d).
        assert expected.pop(f'unsigned int {ns}::FlatStore::scan_home<{lam}>'
                            f'(int, unsigned int, {lam}&, bool)') == 1
        for suffix in ('', ' [clone .cold]'):
            expected[f'void {ns}::FlatStore::scan_visit<{lam}>(int, unsigned long, {ns}::KvObj*, '
                     f'{lam}&, bool){suffix}'] = 1
        scan = (f'unsigned long {ns}::FlatStore::scan<{lam}>(unsigned long, unsigned int, '
                f'{lam}&&, bool) [clone .constprop.0]')
        expected[scan] = 1
        expected[scan + ' [clone .cold]'] = 1
        expected[f'{lam}::operator()({ns}::KvObj*) const'] = 1
        # Integration 0f9c40070f (Redis generic error accounting): GET/SET error replies call
        # the cold recorder, so GCC splits each handler's error tail into a .cold part. The
        # ordinary success bodies are unchanged in the instruction census.
        for handler in (f'void {ns}::(anonymous namespace)::cmd_get<false, true>({ns}::Shard&, {ns}::Op&)',
                        f'void {ns}::(anonymous namespace)::cmd_get<true, false>({ns}::Shard&, {ns}::Op&)',
                        f'void {ns}::(anonymous namespace)::cmd_get<true, true>({ns}::Shard&, {ns}::Op&)',
                        f'void {ns}::(anonymous namespace)::cmd_set<false>({ns}::Shard&, {ns}::Op&)',
                        f'void {ns}::(anonymous namespace)::cmd_set<true>({ns}::Shard&, {ns}::Op&)',
                        f'{ns}::cmd_get_tls({ns}::Shard&, {ns}::Op&)'):
            expected[handler + ' [clone .cold]'] = 1
        # The same integration commit's parser error replies change GCC's outlining of the
        # parser closures (errorstats-first); 1babe0d58a's budget then drops DB0's
        # <true, 0u, false> slice closure. Unedited rlfix5/storefix5 links keep wave14's set.
        for arms in WAVE15_PARSER_ARMS['auto'][ns]:
            op = _parser_op_lambda(ns, arms)
            expected[f'auto {_parser(ns, arms)}::{{lambda(auto:1&&)#1}}::operator()<{op}>({op}&&) const'] = 1
        for arms in WAVE15_PARSER_ARMS['nested'][ns]:
            op = _parser(ns, arms) + '::{lambda()#2}::operator()() const::{lambda(' + ns + '::Op const&)#1}'
            expected[f'auto {_parser(ns, arms)}::{{lambda(auto:1&&)#1}}::operator()<{op}>({op}&&) const'] = 1
        for arms in WAVE15_PARSER_ARMS['slice'][ns]:
            expected[f'{_parser(ns, arms)}::{{lambda({ns}::Slice, unsigned int&)#1}}'
                     f'::operator()({ns}::Slice, unsigned int&) const'] = 1
        for arms in WAVE15_PARSER_ARMS['conflicts'][ns]:
            op = _parser_op_lambda(ns, arms)
            outer = f'{_parser(ns, arms)}::{{lambda(auto:1&&)#1}}::operator()<{op}>({op}&&) const'
            assert expected.pop(f'{ns}::Rob<64u>::read_local_owner_conflicts_before<{outer}'
                                f'::{{lambda({ns}::Op const&)#1}}>(unsigned long, {op}&&)'
                                f'::{{lambda(unsigned long, unsigned long)#1}}'
                                f'::operator()(unsigned long, unsigned long) const') == 1
    return expected


def paper1_inventory_delta(expected):
    """The paper build's exact R7 named-inventory change over wave15: +1/0 bodies.

    Attributed with this audit's own inventory (Binary, off_roles, category) against the
    wave15 release bins/readability-pre-5c363128. These frozen links keep wave15's
    inventory exactly: bins/aofblock-POST-e25f8b6f, bins/blockrace-POST-37ad4491 (xshard
    budgets re-derived to 168498/171965), bins/tornread-PART1-2be78502,
    bins/tornread-PART2-b30bc3bb and tornhold's pre-hold merge af4dffe990 (tornread +
    aofblock + readability phase 2). Only
    bins/tornhold-HOLD-18eb7a98 changes it, and the combined landing's inventory equals
    that link's, so the integration adds nothing of its own. t6wound is harness-only and
    readability phase 2 is binary-identical. The added body stays in the strict byte
    comparison; a missing or extra clone still fails.
    """
    ns, arms = 'tomo_db0', 'false, 32u, false'
    op = _parser(ns, arms) + '::{lambda()#2}::operator()() const::{lambda(' + ns + '::Op const&)#1}'
    # tornhold da3fcab014 (parse-pass read holds): DB0 too outlines wave15's tomo-only nested closure.
    added = f'auto {_parser(ns, arms)}::{{lambda(auto:1&&)#1}}::operator()<{op}>({op}&&) const'
    assert added not in expected
    expected[added] = 1
    return expected


LINKED_DELTAS = {'v121': ('v121',), 'v122': ('v121', 'v122'),
                 'v13': ('v121', 'v122', 'v13')}
LINKED_INVENTORIES = ('v12', *LINKED_DELTAS)
NAMED_INVENTORIES = ('v11', *LINKED_INVENTORIES)


def v11_inventory(binary, version="v11"):
    """Exact ordinary-body inventory for the integrated candidate in the fixture.

    Every emitted clone stays in the byte audit. Inlined baseline work is
    covered by its fused owner-turn caller. The fixture records its source and
    binary digest; integration can change compiler outlining without adding an
    R7 path. Missing/extra clones and ordinary-to-R7 reachability still fail.
    """
    assert version in NAMED_INVENTORIES
    fixtures = Path(__file__).parent / 'fixtures'
    base = 'v12' if version in LINKED_DELTAS else version
    expected = json.loads((fixtures / f'reorder-{base}-inventory.json').read_text())['bodies']
    # Replay exact changes in order so each earlier inventory stays selectable.
    # 1.2.1 replaces the lane walks. 1.2.2 adds the drain progress callback
    # and separate receive and timing helpers in the linked image.
    for patch in LINKED_DELTAS.get(version, ()):
        if patch == 'v13':
            # R0 removes the split executor and de-templates its fused sibling.
            # Check the projection before applying the exact outlining delta.
            assert sum('ExLoopT<false>' in n for n in expected) == 8
            expected = {n.replace('ExLoopT<true>', 'ExLoop'): count
                        for n, count in expected.items() if 'ExLoopT<false>' not in n}
            assert len(expected) == 640
        delta = json.loads((fixtures / f'reorder-{patch}-delta.json').read_text())
        for name, count in delta['removed'].items():
            assert expected[name] == count, name
            del expected[name]
        assert not expected.keys() & delta['added'].keys()
        expected.update(delta['added'])
    actual = {name: len(bodies) for name, bodies in binary.groups.items() if audit.category(name)}
    assert actual == expected, (version + ' named inventory differs: missing=' +
                               repr(sorted(set(expected) - set(actual))) + ' extra=' +
                               repr(sorted(set(actual) - set(expected))) + ' clones=' +
                               repr([name for name in actual.keys() & expected.keys()
                                     if actual[name] != expected[name]]))
    for name in actual:
        for body in binary.groups[name]:
            for instruction in body['ins']:
                assert not re.search(r'::(?:r7_|held_|learn_)|::r7::|::fused_owner_turn<true>', instruction), \
                    'reorder policy reachable directly from ordinary body: ' + name + ': ' + instruction
    if version in LINKED_INVENTORIES:
        return Counter({ns: sum(count for name, count in expected.items()
                               if re.search(r'\b' + ns + r'::', name))
                        for ns in ('tomo', 'tomo_db0', 'tomo_strict', 'tomo_strict_db0')})
    return Counter({ns: sum(count for name, count in expected.items()
                            if ('tomo_db0' if 'tomo_db0::' in name else 'tomo') == ns)
                    for ns in ('tomo', 'tomo_db0')})


def exec1s_inventory(binary, *, snapshot_capped=False, wave14=False, flipfix7=False, wave15=False,
                     paper1=False):
    """Keep wave8's inventory, explicitly account for fused sweep outlining.

    X1 emits one full fused sweep instead of two hot/cold clone pairs in each
    runtime. X3 adds one ordinary owner-turn body per runtime; its R7-specific
    instantiation is proved armed-only by off_roles(). No other body may vanish.
    """
    expected = exec1s_expected(snapshot_capped=snapshot_capped, wave14=wave14,
                               flipfix7=flipfix7, wave15=wave15, paper1=paper1)
    actual = {name: len(bodies) for name, bodies in binary.groups.items() if audit.category(name)}
    label = ('paper1' if paper1 else 'wave15' if wave15 else 'flipfix7' if flipfix7 else
             'wave14' if wave14 else 'wave10' if snapshot_capped else 'exec1s')
    assert actual == expected, label + ' named inventory differs'
    # wave15: +34/-8 bodies over flipfix7 (normal +18/-5, DB0 +16/-3).
    # paper1: +1/0 bodies over wave15 (normal 0, DB0 +1).
    return Counter({'tomo': 176, 'tomo_db0': 177} if paper1 else
                   {'tomo': 176, 'tomo_db0': 176} if wave15 else
                   {'tomo': 163, 'tomo_db0': 163} if flipfix7 else
                   {'tomo': 163, 'tomo_db0': 162} if wave14 else
                   {'tomo': 164, 'tomo_db0': 162} if snapshot_capped else
                   {'tomo': 162, 'tomo_db0': 160})


def wave15_added_bodies(binary=None):
    """Names wave15_inventory_delta adds over flipfix7, for missing-body controls."""
    base = exec1s_expected(snapshot_capped=True, wave14=True, flipfix7=True)
    return [name for name in exec1s_expected(snapshot_capped=True, wave14=True, flipfix7=True,
                                             wave15=True) if name not in base]


def paper1_added_bodies(binary=None):
    """Names paper1_inventory_delta adds over wave15, for missing-body controls."""
    base = exec1s_expected(snapshot_capped=True, wave14=True, flipfix7=True, wave15=True)
    return [name for name in exec1s_expected(snapshot_capped=True, wave14=True, flipfix7=True,
                                             wave15=True, paper1=True) if name not in base]


def exec1s_expected(*, snapshot_capped=False, wave14=False, flipfix7=False, wave15=False,
                    paper1=False):
    path = Path(__file__).resolve().parents[1] / 'tests/fixtures/reorder-inventory.json'
    expected = json.loads(path.read_text())
    for ns in ('tomo', 'tomo_db0'):
        stem = ns + '::ExLoopT<true>::fused_baseline_sweep()'
        for suffix in (' [clone .part.0]', ' [clone .part.0] [clone .cold]'):
            assert expected.pop(stem + suffix) == 2
        expected[stem] = 1
        expected['unsigned int ' + ns + '::ExLoopT<true>::fused_owner_turn<false>()'] = 1
        if snapshot_capped:
            # snapfix 0c5dec1f3 replaces the snapshot-only unbounded drain with
            # explicit masked/unmasked capped bodies. Retain strict comparisons
            # for both replacements, including every clone in both namespaces.
            for fused in ('false', 'true'):
                callback = (ns + '::ExLoopT<' + fused + '>::drain_tasks_snapshot<32u, false>(bool)'
                            '::{lambda(' + ns + '::Task const&)#1}&')
                old = ('unsigned int ' + ns + '::ThreadCtx::drain_tasks<false, ' + callback +
                       '>(' + callback + ')')
                assert expected.pop(old) == 1
                for method in ('drain_tasks_capped', 'drain_tasks_unmasked_capped'):
                    expected[old.replace('::ThreadCtx::drain_tasks<false, ',
                                         '::ThreadCtx::' + method + '<false, 32u, ')] = 1
    if wave14:
        assert snapshot_capped
        # XS-NOTIFY-1 replaces ScriptApplyPins with staged publication; both
        # destructor bodies are also absent in frozen rootcompat f3511f86.
        for ns in ('tomo', 'tomo_db0'):
            retired = (f'{ns}::xshard_execute({ns}::Task const&, {ns}::Shard&, '
                       f'{ns}::Op&, unsigned int)::ScriptApplyPins::~ScriptApplyPins()')
            assert expected.pop(retired) == 1
        # Keep clientcompat 346d035c's newly outlined DB0 scan, including its
        # complete instruction comparison. No extra or missing clone is allowed.
        scan = ('unsigned long tomo_db0::FlatStore::scan<tomo_db0::xshard_execute('
                'tomo_db0::Task const&, tomo_db0::Shard&, tomo_db0::Op&, unsigned int)'
                '::{lambda(tomo_db0::KvObj*)#1}>(unsigned long, unsigned int, '
                'tomo_db0::xshard_execute(tomo_db0::Task const&, tomo_db0::Shard&, '
                'tomo_db0::Op&, unsigned int)::{lambda(tomo_db0::KvObj*)#1}&&, bool)'
                ' [clone .constprop.0]')
        assert scan not in expected
        expected[scan] = 1
    if flipfix7:
        assert wave14
        # The command-scope compiler budget retains all wave14 bodies and emits
        # this additional DB0 scan callback. Compare its complete instructions
        # too; accepting an arbitrary extra callback would weaken the receipt.
        assert FLIPFIX7_CALLBACK not in expected
        expected[FLIPFIX7_CALLBACK] = 1
    if wave15:
        assert flipfix7
        expected = wave15_inventory_delta(expected)
    if paper1:
        assert wave15
        expected = paper1_inventory_delta(expected)
    return expected


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pre')
    parser.add_argument('post')
    parser.add_argument('output')
    parser.add_argument('--inventory', choices=('r7', 'wbrule', 'splitlocal', 'overlapaxe', 'wave5', 'execfair', 'wave6', 'latencyfix', 'wave8', 'exec1s', 'wave10', 'wave14', 'flipfix7', 'wave15', 'paper1', *NAMED_INVENTORIES), default='v13',
                        help='wbrule/splitlocal retain historical inventories; overlapaxe requires the surviving bodies')
    args = parser.parse_args()
    out = Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    audit.self_test()
    pre = audit.Binary(args.pre, out, literal_pools=True)
    post = audit.Binary(args.post, out, literal_pools=True)
    excluded = {'pre': off_roles(pre, shared=args.inventory in NAMED_INVENTORIES),
                'post': off_roles(post, shared=args.inventory in NAMED_INVENTORIES)}
    rows = audit.compare(pre, post, out)
    # The boot-selected db0 runtime duplicates the historical 168-body inventory;
    # the old single-runtime audit had 169. Later inventory deltas are explicit.
    expected = {'tomo': 168, 'tomo_db0': 168} if any(
        'tomo_db0::' in row['name'] for row in rows) else {'tomo': 169}
    if args.inventory in ('wbrule', 'splitlocal', 'overlapaxe', 'wave5', 'execfair', 'wave6'):
        assert set(expected) == {'tomo', 'tomo_db0'}, 'wbrule requires both database runtimes'
        # wbrule carries SplitLocal through flush_ready. These sixteen additional
        # instantiations per runtime keep physical 2s writeback separate from 1s.
        # Require each exact name and retain ALL old and new byte comparisons.
        for namespace in expected:
            added = {'unsigned int ' + namespace + '::IoLoop::flush_ready<' +
                     ', '.join((tls, ep, 'true', unix, sweep, 'true')) + '>()'
                     for tls, ep, unix, sweep in product(('false', 'true'), repeat=4)}
            for binary in (pre, post):
                found = {name for name in binary.groups if name in added}
                assert found == added, f'missing physical split-local WB bodies: {added - found}'
            expected[namespace] += len(added)
    if args.inventory in ('splitlocal', 'overlapaxe', 'wave5', 'execfair', 'wave6'):
        for binary in (pre, post):
            splitlocal_inventory(binary, expected, overlap_removed=args.inventory in ('overlapaxe', 'wave5', 'execfair', 'wave6'),
                                 fliplisten=args.inventory in ('wave5', 'execfair', 'wave6'))
        for namespace in expected:
            expected[namespace] += 14
    if args.inventory in ('overlapaxe', 'wave5', 'execfair', 'wave6'):
        # 198 -> 147 physical bodies per runtime: -32 IO envelopes, -14 parser
        # bodies/closures, -4 retired WB helpers, -1 scheduler body. The renamed
        # fused owner prefetch remains in the audit; only split prefetch is gone.
        for namespace in expected:
            expected[namespace] -= 51
            # perfex: ExLoopT<false>::exec_batch<false, 32ul> is inlined into drain_tasks once the
            # task batch needs no zero-fill, so one split scheduler body per runtime is gone (147 -> 146).
            expected[namespace] -= 1
            owner = f'{namespace}::ExLoopT<true>::prefetch_owner_batch({namespace}::Task const*, unsigned int)'
            for binary in (pre, post):
                assert len(binary.groups.get(owner, ())) == 1, f'missing owner prefetch body: {namespace}'
            # clockcut: the post-dequeue command-clock refresh grows the split executor's
            # exec_batch_prefetched, which GCC now keeps out of line (146 -> 147 per runtime).
            expected[namespace] += 1
            batch = (f'void {namespace}::ExLoopT<false>::exec_batch_prefetched<false>'
                     f'({namespace}::Task const*, unsigned int)')
            for binary in (pre, post):
                assert len(binary.groups.get(batch, ())) == 1, f'missing split batch body: {namespace}'
        # moverfix: normal xshard.o inlines the xshard_execute KEYS/RANDOMKEY
        # atomic_for_each_unique_key<atomic_for_each_side_key<...>> .isra.0
        # body and its cold fragment into xshard_execute (-2), but emits its
        # FlatStore::scan<...> .constprop.0 clone (+1): 146 -> 145. DB0 keeps
        # the two unique-key bodies and inlines scan (146). Budget-only trials
        # retaining those helper bodies change other hot bodies; retain POST.
        # Compare the linked symbols across builds.
        # wave4: both edits compose additively: normal 146+1-1 = 146, DB0 146+1 = 147.
        expected['tomo'] -= 1
    if args.inventory in ('wave5', 'execfair', 'wave6'):
        # The comparison covers seven frozen links.
        # Only fliplisten adds bodies: headline 146/147 + 6/6 = merged 152/153.
        for binary in (pre, post): fliplisten_inventory(binary, expected)
        for namespace in expected: expected[namespace] += 6
    if args.inventory in ('execfair', 'wave6'):
        for binary in (pre, post): execfair_inventory(binary, expected)
        for namespace in expected: expected[namespace] += 3
    if args.inventory == 'wave6':
        for binary in (pre, post): notifycompat_inventory(binary)
        # Headline 152/153 + execfair 3/3 + notifycompat 1/0 = 156/156.
        # Wave 7 retains 156/156: rlfix3/ctlfix/blockfix/persistfix2/atomfix5
        # add no entries; datafix2's older-base normal scan is the same +1
        # already included by notifycompat. Never count that overlap twice.
        expected['tomo'] += 1
    if args.inventory == 'latencyfix':
        for binary in (pre, post): expected = latencyfix_inventory(binary)
    if args.inventory == 'wave8':
        for binary in (pre, post): expected = wave8_inventory(binary)
    if args.inventory in ('exec1s', 'wave10', 'wave14', 'flipfix7', 'wave15', 'paper1'):
        for binary in (pre, post):
            expected = exec1s_inventory(binary, snapshot_capped=args.inventory in ('wave10', 'wave14', 'flipfix7', 'wave15', 'paper1'),
                                       wave14=args.inventory in ('wave14', 'flipfix7', 'wave15', 'paper1'),
                                       flipfix7=args.inventory in ('flipfix7', 'wave15', 'paper1'),
                                       wave15=args.inventory in ('wave15', 'paper1'),
                                       paper1=args.inventory == 'paper1')
    if args.inventory in NAMED_INVENTORIES:
        for binary in (pre, post): expected = v11_inventory(binary, args.inventory)
    counts = (Counter(re.search(r'\b(tomo(?:_strict)?(?:_db0)?)::', row['name'])[1] for row in rows)
              if args.inventory in LINKED_INVENTORIES else
              Counter('tomo_db0' if 'tomo_db0::' in row['name'] else 'tomo' for row in rows))
    assert counts == expected, f'off-path inventory changed: {counts}, expected {expected}'
    def inventory(binary):
        return {name: len(bodies) for name, bodies in binary.groups.items() if audit.category(name)}
    assert inventory(pre) == inventory(post), 'off-path symbols/clone counts changed'
    passed = all(row['equal'] for row in rows)
    result = dict(pre=str(pre.path), post=str(post.path), pre_sha256=pre.sha256,
                  post_sha256=post.sha256, literal_pools=True, excluded_armed=excluded,
                  expected_bodies=expected, inventory=args.inventory, rows=rows, strict_noop=passed)
    (out / 'audit.json').write_text(json.dumps(result, indent=2) + '\n')
    for row in rows:
        if not row['equal']: print('DIFF', row['diff'], row['name'])
    print(f'strict_noop={passed}: {sum(r["equal"] for r in rows)}/{len(rows)} identical bodies')
    raise SystemExit(0 if passed else 1)
