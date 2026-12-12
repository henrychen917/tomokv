#!/usr/bin/env python3
"""Stale-copy negative control and forward regeneration of ordinary accounting."""
from pathlib import Path
import tempfile
import shutil

import r7shadow_sync as sync
import source_tokens as cpp


def main():
    rendered = sync.base.rename('void f() { // f()\n const char* s = "f()"; }', {'f': 'r7_f'})
    assert '// r7_f()' in rendered, 'generated function reference lost its shadow name'
    assert '"f()"' in rendered, 'renaming a comment must not edit a literal'
    busy = sync.strict_busy_envelope()
    loop = busy.index('for (unsigned frames')
    # Decode only the audited cross-client escape forms before S/W admission;
    # all other busy commands retain both fences before their handler.
    escape = busy.index('const bool busy_escape = command_is_busy_escape(*op);', loop)
    assert loop < busy.index('rob.acquire<false>', loop) < escape
    assert escape < busy.index('if (!busy_escape)', escape) < busy.index('broad_all_finished(rob)', loop)
    assert busy.index('broad_all_finished(rob)', loop) < busy.index('strict_commits_visible()', loop) < busy.index('spec->handler', loop)
    assert 'strict_all_finished()' not in busy
    assert busy.count('strict_commits_visible()') == 1
    assert 'barrier_arm(c, BarrierOwner::BusyEscape)' in busy
    assert busy.index('older.spec->flags & CmdFlags::ScriptRoute') < loop
    assert 'remote_busy_wait && !busy_escape' in busy
    emitted = (sync.ROOT / 'src/core/strict_order_r7.inc').read_text()
    assert busy in emitted, 'strict busy parser copy must regenerate with its source'
    bodies, _ = sync.envelopes()
    boot = str(cpp.function(bodies, 'run_fused_server_reordered'))
    # stall11 (AUD-D D-S1-1): the armed progress hook holds AND services held reads.
    assert '->r7_fused_progress_pass()' in boot, 'armed progress must service held reads'
    assert '->r7_fused_baseline_pass()' not in boot, 'a pass without the held service never admits'
    assert '->fused_baseline_pass()' not in boot, 'armed progress must use held admission'
    parser = str(cpp.function(bodies, 'r7_parse_and_dispatch'))
    publication = parser.index('Task t{c, rob.dispatch_id(), -1, nullptr};')
    assert parser.index('r7::parser_stamp(t, *spec, *op, *learning);', publication) < parser.index('rob.publish();', publication)
    post = parser.index('posted = worker.post_task_quiet(self_id, t, sig);', publication)
    assert parser.index('wblat::route_first(*op, worker_id);', publication) < post
    refused = parser.index('if (!posted) {', post)
    assert refused < parser.index('rob.unpublish();', refused) < parser.index('c->reorder_mark_long(t.op_id);', publication)
    assert 'HeldPhase2::serve<HasTls, kEp, IoLoop, Fused>' in str(cpp.function(bodies, 'r7_flush_ready'))
    ordinary = cpp.read(sync.ROOT / 'src/core/io_loop.h')
    assert 'reorder_long_slots' not in ordinary and 'reorder_mark_long' not in ordinary
    beat = 'if (fused_executor_) fused_executor_->r7_learning_beat(pass_ns);'
    assert beat in bodies, 'unbound executor must not receive a learning beat'
    assert 'if (fused_executor_) fused_executor_->long_yield_begin_rotation();' in bodies
    assert bodies.count('if (fused_executor_ && owner_bell->runnable.load(std::memory_order_relaxed))') == 2
    assert 'if (fused_executor_) did += fused_executor_->r7_learning_owner_service(' in bodies
    assert bodies.count('(!fused_executor_ || !fused_executor_->long_yield_park_pending())') == 2
    assert 'if (fused_executor_) fused_executor_->long_yield_rotation(true);' in bodies
    # Removing the fix must be rejected as a stale generated envelope.
    with tempfile.TemporaryDirectory() as temp:
        copied = Path(temp) / 'reorder.cc'
        original = (sync.ROOT / 'src/core/reorder.cc').read_text()
        assert beat in original
        # Each ownerless counter guard is required by the generated runtime.
        for counter, statement in (
            ('OrderedAdmissions', 'held->counts[r7::OrderedAdmissions] += n;'),
            ('UnsampledBatches', '++held->counts[r7::UnsampledBatches];'),
            ('ProgressPasses', '++held->counts[r7::ProgressPasses];'),
        ):
            import re
            pattern = r'if \(auto\* held = srv_->held_owner\(self_->id\(\)\)\)\s*' + re.escape(statement)
            mutant, count = re.subn(pattern,
                statement.replace('held->', 'srv_->held_owner(self_->id())->'), original)
            assert count == 1, counter
            copied.write_text(mutant)
            try:
                sync.base.update(copied, bodies, False)
            except ValueError as error:
                assert 'stale R7 envelope' in str(error)
            else:
                raise AssertionError(f'{counter} null-owner guard deletion passed')
        copied.write_text(original.replace(beat, 'fused_executor_->r7_learning_beat(pass_ns);', 1))
        try:
            sync.base.update(copied, bodies, False)
        except ValueError as error:
            assert 'stale R7 envelope' in str(error)
        else:
            raise AssertionError('null-executor guard deletion control passed')
    barrier_source = (sync.ROOT / 'src/core/reorder.cc').read_text()
    assert sync.held_reorderbarrier(barrier_source) == barrier_source
    begin = barrier_source.index('template <bool Fused>\ntemplate <bool IofusedPrivateQueue>\nvoid ExLoopT<Fused>::held_admit_special')
    end = barrier_source.index('template <bool Fused>\ntemplate <bool IofusedPrivateQueue>\nvoid ExLoopT<Fused>::held_batch', begin)
    removed = (barrier_source[:begin] + barrier_source[end:]).replace(
        '            held_admit_special<IofusedPrivateQueue>(task);\n            ordinary(&task, 1);',
        '            held_admit_all<IofusedPrivateQueue>(r7::BarrierAdmissions);\n            ordinary(&task, 1);', 1)
    assert sync.held_reorderbarrier(removed) == barrier_source, 'connection barrier deletion must regenerate'
    deep_source = (sync.ROOT / 'src/core/reorder.cc').read_text()
    assert sync.held_reorderdeep(deep_source) == deep_source
    ramp_begin = deep_source.index('    unsigned multiplier = held.deep_multiplier(now);')
    ramp_end = deep_source.index('#ifdef TOMO_HELD_UNIT\n    if (held_test_control_ == 9', ramp_begin)
    deleted = deep_source[:ramp_begin] + "    unsigned multiplier = deep ? std::min(held.size / r7::kHeldDeep, 4u) : 1;\n" + deep_source[ramp_end:]
    assert sync.held_reorderdeep(deleted) == deep_source, 'deleted time ramp must regenerate'
    root = sync.ROOT
    with tempfile.TemporaryDirectory() as temp:
        target = Path(temp)
        # Type and callee bindings may live outside the three envelope headers.
        shutil.copytree(root / 'src', target / 'src')
        # clientcompat lets owners publish TRACKING acknowledgements during
        # LB's IoDrain. The armed copy must retain that same progress rule;
        # otherwise the pending acknowledgement can prevent the drain itself.
        copied = target / 'src/core/reorder.cc'
        original_copy = cpp.read(copied)
        freeze = 'const bool lb_frozen = lb_controller_armed_ && srv_->lb_stage() == LbStage::ExDrain;'
        assert original_copy.count(freeze) == 1
        copied.write_text(original_copy.replace(freeze,
            'const bool lb_frozen = lb_controller_armed_ && srv_->lb_dispatch_paused();', 1))
        sync.ROOT = target
        try:
            bodies, _ = sync.envelopes()
            try:
                sync.base.update(copied, bodies, False)
            except ValueError as error:
                assert 'stale R7 envelope' in str(error)
            else:
                raise AssertionError('stale tracking/LB freeze negative control passed')
            sync.base.update(copied, bodies, True)
            assert cpp.tokens(cpp.read(copied)) == cpp.tokens(original_copy)
            # An explicit write must refresh layout even when tokens already match.
            refreshed = '\n\n' + bodies
            sync.base.update(copied, refreshed, True)
            region = copied.read_text().split(sync.base.BEGIN, 1)[1].split(sync.base.END, 1)[0]
            assert region == refreshed, 'token-equal regeneration left stale layout'
            stamp = copied.stat().st_mtime_ns
            sync.base.update(copied, refreshed, True)
            assert copied.stat().st_mtime_ns == stamp, 'unchanged regeneration rewrote the file'
        finally:
            sync.ROOT = root
        io = target / 'src/core/io_loop.h'
        original = cpp.read(io)
        needle = 'self_->sample_depth(pass_ns / 1000)'
        assert needle in original, 'accounting mutation must edit a real sample site'
        # This is a generator input, not a C++ build: exercise the spelling that
        # the old generator explicitly prohibited in an ordinary envelope.
        io.write_text(original.replace(needle, 'self_->sample_depth(busy.start_ns() / 1000)', 1))
        sync.ROOT = target
        try:
            bodies, declarations = sync.envelopes()
            assert bodies.count('fused_executor_->fused_owner_turn<true>()') == 2
            assert 'fused_executor_->fused_owner_turn()' not in bodies
            assert 'self_->sample_depth(busy.start_ns() / 1000)' in bodies
            path = target / 'src/core/reorder.cc'
            try:
                sync.base.update(path, bodies, False)
            except ValueError as error:
                assert 'stale R7 envelope' in str(error)
            else:
                raise AssertionError('stale-envelope negative control passed')
            sync.base.update(path, bodies, True)
            sync.base.update(path, bodies, False)
            for owner, name in (('ExLoopT<Fused>', 'ex_loop.h'), ('IoLoop', 'io_loop.h')):
                generated = ''.join('    ' + line + '\n' for line in declarations[owner].splitlines())
                sync.base.update(target / 'src/core' / name, generated, True)
                sync.base.update(target / 'src/core' / name, generated, False)
        finally:
            sync.ROOT = root
    print('PASS stale R7 envelope rejected; tracking/LB freeze and accounting regenerate and check')


if __name__ == '__main__':
    main()
