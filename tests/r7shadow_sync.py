#!/usr/bin/env python3
"""Check/regenerate the isolated armed IO call graph; never execute a server.

This supersedes tools/reorder_sync.py for this lane: shadow dispatch must cover
fused IO, TLS, epoll, buffered reparsing, and fused read-local demotion.
The ordinary definitions stay unchanged except for cold role-entry selectors.
"""
import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import reorder_sync as base
import source_tokens as cpp

IO = ('run_loop', 'sweep', 'visit_active_rotating', 'flush_ready', 'admit_fd', 'admit_retained_fd', 'adopt_client',
      'arm_tls_recv', 'drive_tls', 'epoll_accept', 'epoll_pass',
      'on_accept', 'on_cqe', 'on_recv', 'on_recv_multishot', 'on_tls_recv',
      'on_tls_socket_poll', 'parse_and_dispatch', 'fused_demote_local_read_batch')


def strict_busy_envelope():
    # Busy service has its own ingress, outside parse_and_dispatch. Keep the
    # relaxed body untouched and give the strict copy the same S/W admission.
    source = str(cpp.function(cpp.read(ROOT / 'src/core/script_busy.inc'), 'script_busy_parse'))
    source = source.replace('DispatchResult script_busy_parse(Client* c)',
                            'IoLoop::DispatchResult IoLoop::strict_script_busy_parse(Client* c)', 1)
    anchor = '        auto& rob = c->rob();'
    assert source.count(anchor) == 1
    source = source.replace(anchor, anchor + "\n        const auto pass_rpos = c->rpos();", 1)
    # Decode the escape form before S/W admission. The ordinary strict parser
    # redirects here first when busy; only these cross-client controls bypass it.
    anchor = '            const bool busy_escape = command_is_busy_escape(*op);'
    assert source.count(anchor) == 1
    source = source.replace(anchor, anchor + """
            if (!busy_escape) {
#ifndef TOMO_STRICT_NC_FENCE
                if (!broad_all_finished(rob)) {
                    note_strict_wait(StrictOrderEvent::Unfinished);
                    return c->rpos() == pass_rpos ? DispatchResult::NeedInput : DispatchResult::Progress;
                }
#endif
                if (!strict_commits_visible()) {
                    note_strict_wait(StrictOrderEvent::Watermark);
                    return DispatchResult::Progress;
                }
            }""", 1)
    return ("#if !TOMO_STRICT_BUILD\n" + source + "\n#else\n"
            "IoLoop::DispatchResult IoLoop::strict_script_busy_parse(Client* c) {\n"
            "    return script_busy_parse(c);\n}\n#endif")


def removal_inventory(root):
    root = Path(root)
    removed = ('Targeted' + 'Ifid', 'SuppressOrdinary' + 'ActiveMark',
               'mark_active_' + 'known', 'multi_dispatch_entry_' + 'iofused',
               'multi_owner_pass_entry_' + 'iofused')
    hits, calls = [], 0
    for directory in ('src', 'tests'):
        for path in sorted((root / directory).rglob('*')):
            if path.suffix not in ('.h', '.cc', '.inc'):
                continue
            source = cpp.read(path)
            code = cpp.tokens(source)
            if directory == 'src':
                hits.extend((str(path.relative_to(root)), token) for token in code if token in removed)
            for i, token in enumerate(code):
                if token not in ('parse_and_dispatch', 'r7_parse_and_dispatch') or code[i+1:i+2] != ('<',):
                    continue
                depth, arity, j = 1, 1, i + 2
                while j < len(code) and depth:
                    if code[j] == '<': depth += 1
                    elif code[j] == '>': depth -= 1
                    elif code[j] == ',' and depth == 1: arity += 1
                    j += 1
                if not depth and code[j:j+1] == ('(',):
                    calls += 1
                    assert arity <= 3, ('obsolete IO call arity', str(path), arity)
    assert not hits, ('removed IO interface reintroduced', hits)
    assert calls, 'missing parser call inventory'
    for filename, name in (('io_loop.h', 'parse_and_dispatch'), ('reorder.cc', 'r7_parse_and_dispatch')):
        parser = cpp.function(cpp.read(root / 'src/core' / filename), name)
        assert 'IofusedPrivateQueue' not in cpp.tokens(parser), 'removed private-queue IO interface/body'

    return dict(okay=True, removed=list(removed), scope='all production C++ source')


def function(source, name, member=True):
    return cpp.Source(base.function(source, name, member))


def envelopes():
    ex = cpp.read(ROOT / 'src/core/ex_loop.h')
    io = cpp.read(ROOT / 'src/core/io_loop.h')
    boot = cpp.read(ROOT / 'src/core/genthread.cc')
    start = io.index('    class ReadLocalDemotionPlan {')
    end = io.index('\npublic:\n    bool fused_demote_local_read_batch(', start)
    demotion = cpp.Source(base.rename(io[start:end].rstrip(), {'ReadLocalDemotionPlan': 'r7_ReadLocalDemotionPlan'}))
    demotion = demotion.replace('class r7_ReadLocalDemotionPlan {', 'class IoLoop::r7_ReadLocalDemotionPlan {')
    needle = 'Task{client_, storage_->ids[i], -1, nullptr}'
    assert demotion.count(needle) == 1
    demotion = demotion.replace(needle,
        'r7::learn_stamped(Task{client_, storage_->ids[i], -1, nullptr}, loop_->srv_->reorder_learning())')
    # Clone the ordinary service envelope; only marked clients take the hint
    # walk and retirement cleanup. Uniform GET pays one word test per visit.
    wb = cpp.read(ROOT / 'src/core/wb_rule.h')
    phase = str(cpp.function(wb, 'serve'))
    start = phase.index('            Reason reason = Reason::Other;')
    end = phase.index('\n        }\n        work += served;', start)
    visit = phase[start:end].replace('continue;', 'return;')
    visit = visit.replace('defer(*c, loop.wb_config_, &reason, loop.wb_clock_)',
        '([&] { if constexpr (Marked) return held_defer(*c, loop.wb_config_, &reason, loop.wb_clock_); '
        'else return defer(*c, loop.wb_config_, &reason, loop.wb_clock_); }())')
    visit = '\n'.join('    ' + line for line in visit.splitlines())
    visit = '                [[maybe_unused]] auto cleanup = [&] { if constexpr (Marked) return HeldRetireMarks(*c); else return 0; }();\n' + visit
    phase = phase[:start] + ('            auto visit = [&]<bool Marked>() __attribute__((always_inline)) {\n' + visit +
        '\n            };\n            if (__builtin_expect(c->reorder_long_slots() != 0, false)) visit.template operator()<true>();'
        '\n            else visit.template operator()<false>();') + phase[end:]
    bodies, declarations = ['namespace wb_rule {\nstruct HeldPhase2 {\n' + phase + '\n};\n}', demotion], {}
    # The sampler splits at most one task out of an ordinary batch. Unsampled
    # spans use the existing prefetch/weave/slowlog bodies without a copied loop.
    learning_decls = ['template <bool IofusedPrivateQueue = false> void learn_exec_batch_prefetched(const Task* batch, uint32_t n);']
    bodies.append("""template <bool Fused>
 template <bool IofusedPrivateQueue>
 void ExLoopT<Fused>::learn_exec_batch_prefetched(const Task* batch, uint32_t n) {
    auto dispatch = [&](const Task* tasks, uint32_t count) {
#ifdef TOMO_HELD_UNIT
        ++held_test_exec_spans_;
#endif
        exec_batch_prefetched<IofusedPrivateQueue>(tasks, count);
    };
    learning_ = srv_->reorder_learning();
    auto& worker = learning_->workers[self_->id()];
    if (!ordered_deferred_.empty()) {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ != 30)
#endif
        {
            for (unsigned i = 0; i < n; ++i) ordered_deferred_.push_back(batch[i]);
            if (auto* held = srv_->held_owner(self_->id()))
                held->counts[r7::OrderedAdmissions] += n;
            return;
        }
    }
    if (worker.countdown >= n) {
        worker.countdown -= n;
        dispatch(batch, n);
        return;
    }
    const unsigned prefix = worker.countdown;
    worker.countdown = 0;
    if (prefix) dispatch(batch, prefix);
    auto ticket = r7_learning_sample(batch[prefix]);
    if (!ticket.worker) {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ != 33 && held_test_control_ != 36)
#endif
        {
            if (auto* held = srv_->held_owner(self_->id()))
                ++held->counts[r7::UnsampledBatches];
            worker.countdown -= std::min<uint64_t>(worker.countdown, n - prefix - 1);
            dispatch(batch + prefix, n - prefix);
            return;
        }
    }
    auto sample_clock = [this] {
#ifdef TOMO_HELD_UNIT
        return held_clock();
#else
        return now_ns();
#endif
    };
    if (ticket.worker) ticket.start(*ticket.worker, ticket.cell, sample_clock);
    dispatch(batch + prefix, 1);
    ticket.finish(xshard_retries_.empty(), sample_clock);
    if (prefix + 1 < n) {
        worker.countdown -= std::min<uint64_t>(worker.countdown, n - prefix - 1);
        dispatch(batch + prefix + 1, n - prefix - 1);
    }
 }
""")
    continuation = cpp.read(ROOT / 'src/core/ex_long_yield.inc')
    methods = ('long_yield_rotation',)
    names = {name: 'learn_' + name for name in methods}
    for method in methods:
        body = str(base.rename(cpp.function(continuation, method), names))
        if method == 'long_yield_rotation':
            needle = '        const uint64_t started = p.arm.latency_tracking ? latency_tracking_start() : 0;'
            assert body.count(needle) == 1
            body = body.replace(needle, '        auto sample = abandon ? r7::LearnTicket{} : r7_learning_sample(p.task);\n        if (sample.worker) sample.start(*sample.worker, sample.cell, [] { return now_ns(); });\n' + needle)
            needle = '        if (p.arm.latency_tracking && !abandon)'
            assert body.count(needle) == 1
            body = body.replace(needle, '        sample.finish(!abandon, [] { return now_ns(); });\n' + needle)
        signature, rest = body.split('{', 1)
        learning_decls.append(signature.rstrip() + ';')
        signature = re.sub(r'\s*=\s*(?:false|true|nullptr)\b', '', signature)
        signature = signature.replace('learn_' + method + '(', 'ExLoopT<Fused>::learn_' + method + '(', 1)
        bodies.append('template <bool Fused>\n' + signature + '{' + rest)

    # Keep the ordinary read-local drain text untouched. Only the armed copy folds
    # ranks while gathering, just like the ordinary armed inbox drain.
    body = cpp.Source(cpp.function(ex, 'drain_tasks_read_local_interleaved').strip())
    body = body.replace('drain_tasks_read_local_interleaved(', 'r7_drain_tasks_read_local_interleaved(', 1)
    body = body.replace('uint32_t held = 0;', 'uint32_t held = 0;\n        r7::HeldBatchFold fold;')
    body = body.replace('std::construct_at(&batch[held++], task);',
                        'std::construct_at(&batch[held++], task);\n            fold.add(batch, held);')
    body = body.replace('exec_batch<IofusedPrivateQueue>(batch, held);',
                        'held_batch<IofusedPrivateQueue>(batch, held, fold.ranks, fold.multi);', 2)
    body = body.replace('held = 0;\n            return true;', 'held = 0; fold = {};\n            return true;')
    signature, rest = body.split('{', 1)
    learning_decls.append(signature.rstrip() + ';')
    signature = re.sub(r'\s*=\s*false', '', signature).replace('r7_drain_tasks_read_local_interleaved(',
        'ExLoopT<Fused>::r7_drain_tasks_read_local_interleaved(', 1)
    bodies.append('template <bool Fused>\n' + signature + '{' + rest)

    for owner, source, methods in (('ExLoopT<Fused>', ex, base.EX), ('IoLoop', io, IO)):
        names = {name: 'r7_' + name for name in methods}
        if owner.startswith('Ex'):
            names.update(drain_tasks='r7_drain_tasks')
        else:
            names.update({name: 'r7_' + name for name in base.EX if name.startswith('fused_')})
            names['parse_entry'] = 'r7_parse_entry'
        decls = []
        for method in methods:
            body = cpp.Source(base.rename(function(source, method), names))
            if 'drain_tasks_read_local_interleaved<IofusedPrivateQueue>' in body:
                body = body.replace('drain_tasks_read_local_interleaved<IofusedPrivateQueue>',
                                    'r7_drain_tasks_read_local_interleaved<IofusedPrivateQueue>')
            opening = body.index('{') + 1
            body = body[:opening] + '\n    TOMO_R7_PATH();' + body[opening:]
            if owner == 'IoLoop' and method == 'run_loop':
                body = body.replace('const uint64_t pass_ns = tenure.pass();',
                    'const uint64_t pass_ns = tenure.pass();\n            if constexpr (Fused) if (fused_executor_) fused_executor_->r7_learning_beat(pass_ns);')
                body = body.replace('fused_executor_->long_yield_owner_service(',
                    'fused_executor_->r7_learning_owner_service(')
            if method == 'run_loop':
                # Extra owner opportunities must use the same guarded R7 pass
                # as the ordinary owner opportunity in this envelope.
                needle = 'fused_executor_->fused_owner_turn()'
                assert body.count(needle) == 2
                body = body.replace(needle, 'fused_executor_->fused_owner_turn<true>()', 2)
                # Fixtures may enter the fused scope without binding an executor.
                # Keep these guards confined to the generated armed envelope.
                body = body.replace('if constexpr (Fused) fused_executor_->long_yield_begin_rotation();',
                                    'if constexpr (Fused) if (fused_executor_) fused_executor_->long_yield_begin_rotation();')
                body = body.replace('if (owner_bell->runnable.load(std::memory_order_relaxed))',
                                    'if (fused_executor_ && owner_bell->runnable.load(std::memory_order_relaxed))', 2)
                body = body.replace('if constexpr (Fused)\n                    did += fused_executor_->r7_learning_owner_service(',
                                    'if constexpr (Fused)\n                    if (fused_executor_) did += fused_executor_->r7_learning_owner_service(')
                body = body.replace('!fused_executor_->long_yield_park_pending()',
                                    '(!fused_executor_ || !fused_executor_->long_yield_park_pending())', 2)
                # Accounting belongs to the ordinary envelope. Copy its current
                # clock/sample sites too, including later accounting fixes.
                body = body.replace('DatabaseMapTestHooks::loop_pass(*srv_, *self_, 0);',
                                    'DatabaseMapTestHooks::loop_pass(*srv_, *self_, 1);')
                # Include the cold armed-role binding in the same IO tenure.
                opening = body.spans('IoTenure tenure(sig);')[0][1]
                body = body[:opening] + '''
    // Bind once at armed fused IO role entry.
    if constexpr (Fused) if (fused_executor_ && srv_->read_local_enabled() && r7::shadow_available())
        fused_executor_->bind_read_local_demotion(this,
            [](void* p, Client* client, const uint64_t* probed,
               const ReadLocalFallbackReason* fallbacks, uint32_t count, uint32_t& demoted) {
                return static_cast<IoLoop*>(p)->r7_fused_demote_local_read_batch(
                    client, probed, fallbacks, count, demoted);
            });
''' + body[opening:]
            if method == 'fused_demote_local_read_batch':
                opening = body.index('{') + 1
                body = body[:opening] + '''
    if (!r7::shadow_available())
        return fused_demote_local_read_batch(client, probed, fallbacks, probed_count, demoted);
''' + body[opening:]
                body = body.replace('ReadLocalDemotionPlan plan;', 'r7_ReadLocalDemotionPlan plan;')
            if owner == 'IoLoop' and method == 'flush_ready':
                body = body.replace('Phase2::serve<', 'HeldPhase2::serve<')
                body = body.replace('strict_serve<HasTls, kEp, Fused>()', 'strict_serve<HasTls, kEp, Fused, true>()')
            if method == 'fused_baseline_pass':
                opening = body.index('{') + 1
                body = body[:opening] + '\n    if (auto* held = srv_->held_owner(self_->id())) ++held->counts[r7::ProgressPasses];' + body[opening:]
            if method == 'parse_and_dispatch':
                # gatefix23 gave each emitted assertion its own inventory salt.
                # Preserve the approved condition and salt in the armed copy.
                condition = 'scatter_dispatch.barrier || !(spec->flags & CmdFlags::Write)'
                needle = 'TOMO_ASSERT(' + condition + ');'
                assert body.count(needle) == 1
                body = body.replace(needle, 'TOMO_ASSERT_SALT(' + condition + ', 1);')
                # Strict synthetic readers retain the connection position.
                # The armed parser must stop this pass when admission waits;
                # keep this transformation in the generator, not only its copy.
                needle = '            if (strict_read_dispatch_entry(*this, conn, *op, consumed)) continue;'
                assert body.count(needle) == 1
                body = body.replace(needle, '''if constexpr (Strict) {
                if (strict_read_dispatch_entry(*this, conn, *op, consumed)) {
                    if (conn.atomic_backpressure()) break;
                    continue;
                }
            }''')
                opening = body.index('{') + 1
                body = body[:opening] + '''
    // PAD A delegates to the inherited parser before any shadow scratch or scan.
    if (!r7::shadow_available())
        return parse_and_dispatch<NoBorrow, BatchOps, Strict>(c);
    // Command bytes resolve static fallback and holdability before publication.
    auto* learning = srv_->reorder_learning();
''' + body[opening:]
                needle = 'Task t{c, rob.dispatch_id(), -1, nullptr};'
                assert body.count(needle) == 1
                body = body.replace(needle, needle + '\n            r7::parser_stamp(t, *spec, *op, *learning);')
                body = body.replace('Fused, ReadLocalDemotionPlan,', 'Fused, r7_ReadLocalDemotionPlan,')
                # After successful publication only; refused pushes leave no hint.
                needle = '            pass_hold_end = rob.dispatch_id();\n#ifdef TOMO_CORE_CONCURRENCY_TEST'
                assert body.count(needle) == 1
                body = body.replace(needle,
                    '            if (t.shard == ~int32_t{2} && (spec->flags & CmdFlags::Readonly) &&\n'
                    '                !(spec->flags & (r7::kExReorderSpecial | CmdFlags::Write | CmdFlags::SnapshotWrite)))\n'
                    '                c->reorder_mark_long(t.op_id);\n' + needle)

            signature, rest = body.split('{', 1)
            decls.append(signature.rstrip() + ';')
            signature = re.sub(r'\s*=\s*(?:false|true|void|nullptr|0|kGenthreadExBatchOps)\b', '', signature)
            signature = cpp.Source(signature).replace('r7_' + method + '(', owner + '::r7_' + method + '(', 1)
            if method == 'parse_and_dispatch':
                signature = signature.replace('DispatchResult ', 'IoLoop::DispatchResult ')
            if owner.startswith('Ex'):
                signature = 'template <bool Fused>\n' + signature
            bodies.append(signature + '{' + rest)
        if owner.startswith('Ex'):
            decls.extend(learning_decls)
        declarations[owner] = '\n'.join(decls)
    bodies.append(base.rename(function(boot, 'IoLoop::run_fused', False),
                             {'run_fused': 'run_fused_reordered', 'run_loop': 'r7_run_loop'}))
    bodies.append('namespace {\n' + base.rename(function(boot, 'pin_fused_thread', False), {}) + '\n}')
    # The snapshot progress hook is the only fused_baseline_pass in this boot body. The armed
    # hook also runs the held service (stall11, AUD-D D-S1-1): reorder.cc's authored prefix.
    bodies.append('static ' + base.rename(function(boot, 'run_fused_server', False),
                    {'run_fused_server': 'run_fused_server_reordered', 'run_fused': 'run_fused_reordered',
                     'fused_baseline_pass': 'r7_fused_progress_pass'}))
    generated = '\n\n'.join(bodies) + '\n'
    names = {'r7_' + name for name in (*IO, *base.EX)}
    for name in sorted(names):
        spans = [token for token in cpp.lex(generated) if token.text == name]
        if not spans: raise ValueError('missing generated binding: ' + name)
        at = spans[0].start
        generated = generated[:at] + '/* TOMO_TOOL_BIND ' + name + ' */' + generated[at:]
    return generated, declarations


def held_revision9(source):
    """Upgrade the authored held prefix; generated envelopes remain separate."""
    replacements = [('uint32_t nthreads) {\n    TOMO_R7_PATH();',
      'uint32_t nthreads,\n                         const r7::HeldOwner* held) {\n    TOMO_R7_PATH();'),
     ('    char row_buffer[512];',
      '    uint64_t admissions = 0, peak = 0;\n'
      '    if (held)\n'
      '        for (uint32_t tid = 0; tid < nthreads; ++tid) {\n'
      '            admissions += '
      'held[tid].snapshot[r7::HeldAdmissions].load(std::memory_order_relaxed);\n'
      '            peak += held[tid].snapshot[r7::HeldPeak].load(std::memory_order_relaxed);\n'
      '        }\n'
      '    char row_buffer[512];'),
     ('"reorder_permuted_runs:%llu\\r\\nreorder_max_batch:%u\\r\\nreorder_shadow:%u\\r\\n",',
      '"reorder_permuted_runs:%llu\\r\\nreorder_max_batch:%u\\r\\nreorder_shadow:%u\\r\\n"\n'
      '        "reorder_held_admissions:%llu\\r\\nreorder_held_peak:%llu\\r\\n",'),
     ('permutations), largest_batch, r7::shadow_available());',
      'permutations), largest_batch, r7::shadow_available(),\n'
      '        static_cast<unsigned long long>(admissions), static_cast<unsigned long long>(peak));'),
     ('    auto& held = *srv_->held_owner(self_->id());\n    auto ordinary',
      '    auto& held = *srv_->held_owner(self_->id());\n'
      '    // Batch evidence is independent of the ordinary execution sub-batches.\n'
      '    ReorderResult evidence{};\n'
      '    for (unsigned i = 1; i < n; ++i)\n'
      '        if (batch[i].client != batch[0].client) { evidence.multi_client_runs = 1; break; }\n'
      '    auto note = [&] { srv_->mode_schedule_stats(self_->id()).note_reorder(n, evidence); };\n'
      '    auto ordinary'),
     ('if (!long_rank) { ordinary(batch, n); return; }',
      'if (!long_rank) { ordinary(batch, n); note(); return; }'),
     ('if (held.size) ++held.counts[r7::ShortPassHeld];',
      'if (held.size) {\n'
      '                ++held.counts[r7::ShortPassHeld];\n'
      '                evidence.permuted_runs = 1;\n'
      '            }'),
     ('    held.publish();\n}\n\ntemplate <bool Fused>\nuint32_t ExLoopT<Fused>::held_owner_service',
      '    held.publish();\n'
      '    note();\n'
      '}\n'
      '\n'
      'template <bool Fused>\n'
      'uint32_t ExLoopT<Fused>::held_owner_service'),
     ('    const auto service = long_yield_service(now - held.service_end, long_yield_quantum_ns_,',
      '    unsigned multiplier = deep ? std::min(held.size / r7::kHeldDeep, 4u) : 1;\n'
      '#ifdef TOMO_HELD_UNIT\n'
      '    if (held_test_control_ == 9 || held_test_control_ == 10) multiplier = 1;\n'
      '#endif\n'
      '    // Scale both inputs: rule A guarantees the resulting full budget. Saturate\n'
      '    // the cold extreme rather than allowing a wrapped budget to starve service.\n'
      '    auto scale = [multiplier](uint64_t value) {\n'
      '        return value > UINT64_MAX / multiplier ? UINT64_MAX : value * multiplier;\n'
      '    };\n'
      '    const auto service = long_yield_service(scale(now - held.service_end), '
      'scale(long_yield_quantum_ns_),'),
     ('    held.service_end = long_yield_service_end_ = held_clock();',
      '    if (deep) held.counts[r7::DeepUnits] += service.slices;\n'
      '    held.service_end = long_yield_service_end_ = held_clock();')]
    for old, new in replacements:
        if new in source:
            continue
        if old in source:
            source = source.replace(old, new, 1)
        else:
            raise ValueError('missing held runtime source: ' + old)
    return source


def held_revision10(source):
    if '// Revision 13: constant batch decision' in source:
        return source
    if '// Revision 10 admission window' in source:
        source = source.replace('held.short_seen = true; ', '')
        start = source.index('    // Revision 10 admission window') + len('    // Revision 10 admission window\n')
        end = source.index('    unsigned run = 0, count = 0;', start)
        source = source[:start] + """    // The no-debt scan reads only task words. An all-long unprotected batch
    // uses precisely the ordinary body, too; no Op metadata or membership probe.
    if (!held.size) {
        unsigned longs = 0;
        bool short_rank = false;
        bool protect = held.protected_now();
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 12) protect = true;
#endif
        for (unsigned i = 0; i < n; ++i) {
#ifdef TOMO_HELD_UNIT
            if (held_test_control_ == 8) { uint8_t rank; r7::candidate(batch[i], rank); }
#endif
            const unsigned rank = batch[i].shard < 0 ?
                (static_cast<uint32_t>(~batch[i].shard) >> 7) & 3 : 0;
            short_rank |= rank == 1;
            if (rank == 2) { ++longs; if (protect) break; }
        }
        if (!longs || (!protect && !short_rank)) {
            if (short_rank) held.last_short_ns = held.rotation_ns;
            if (longs) {
                held.counts[r7::UnprotectedRuns] += longs;
                held.snapshot[r7::UnprotectedRuns].store(held.counts[r7::UnprotectedRuns], std::memory_order_relaxed);
            }
            ordinary(batch, n); note(); return;
        }
    }
""" + source[end:]
        source = source.replace('        if (rank != 2) { held.last_short_ns = held.rotation_ns; }\n', '')
        source = source.replace('            runnable(i);',
            '            if (rank != 2) held.last_short_ns = held.rotation_ns;\n            runnable(i);', 1) if 'if (rank != 2) held.last_short_ns' not in source else source
        return source
    source = source.replace('    // Uniform batches retain', '    // Revision 10 admission window\n    // Uniform batches retain', 1)
    source = source.replace('if (!long_rank) { ordinary(batch, n); note(); return; }',
        'if (!long_rank) { held.last_short_ns = held.rotation_ns; ordinary(batch, n); note(); return; }', 1)
    source = source.replace('        if (holdable && (rank == 2 || follower)) {',
        '        if (rank != 2) { held.last_short_ns = held.rotation_ns; }\n'
        '        bool protect = held.protected_now() || held.size || follower;\n'
        '#ifdef TOMO_HELD_UNIT\n'
        '        if (held_test_control_ == 12) protect = true;\n'
        '#endif\n'
        '        if (holdable && ((rank == 2 && protect) || follower)) {', 1)
    source = source.replace('        } else {\n#ifdef TOMO_HELD_UNIT\n            if (held_test_control_ != 2)',
        '        } else {\n'
        '            if (holdable && rank == 2 && !protect) ++held.counts[r7::UnprotectedRuns];\n'
        '#ifdef TOMO_HELD_UNIT\n            if (held_test_control_ != 2)', 1)
    source = source.replace('long_yield_service(scale(now - held.service_end), scale(long_yield_quantum_ns_),',
        'long_yield_service(\n'
        '#ifdef TOMO_HELD_UNIT\n'
        '        deep && held_test_control_ != 11 ? 0 : scale(now - held.service_end),\n'
        '#else\n'
        '        deep ? 0 : scale(now - held.service_end),\n'
        '#endif\n'
        '        scale(long_yield_quantum_ns_),', 1)
    source = source.replace('// Scale both inputs: rule A guarantees the resulting full budget. Saturate',
        '// Deep rule A uses only multiplier*Q, independent of short-phase time. Saturate', 1)
    return source


def held_revision19(source):
    marker = '// Revision 19: consecutive short followers form one ordinary batch.'
    if marker in source:
        return source
    needle = 'template <bool Fused>\ntemplate <bool IofusedPrivateQueue>\nvoid ExLoopT<Fused>::held_admit_all'
    body = '''template <bool Fused>
void ExLoopT<Fused>::held_admit_unit(uint64_t start) {
    // Revision 19: consecutive short followers form one ordinary batch.
    auto& held = *srv_->held_owner(self_->id());
    if (held.entry(0).task.shard != ~int32_t{1} ||
        snapshot_owner_state_ != SnapshotOwnerState::None) {
        held_admit_one(0, r7::HeldAdmissions);
        return;
    }
    Task tasks[kExecBatch];
    unsigned count = 0;
    while (held.size && count < kExecBatch) {
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ != 19)
#endif
        if (held.entry(0).task.shard != ~int32_t{1}) break;
        const auto entry = held.take(0);
        tasks[count++] = entry.task;
        held.counts[r7::HeldWaitMaxNs] = std::max(held.counts[r7::HeldWaitMaxNs], start - entry.since);
#ifdef TOMO_HELD_UNIT
        if (held_test_control_ == 18) break;
#endif
    }
    held.counts[r7::HeldAdmissions] += count;
    ++held.counts[r7::FollowerBatches];
    held.counts[r7::FollowerBatchTasks] += count;
    // Ordinary prefetch sweeps, sampling individual commands, never the run.
    // Full run time is charged to the existing service budget.
    learn_exec_batch_prefetched(tasks, count);
}

'''
    assert source.count(needle) == 1
    source = source.replace(needle, body + needle)
    needle = '                held_admit_one(0, r7::HeldAdmissions);'
    assert source.count(needle) == 1
    return source.replace(needle, '                held_admit_unit(started);')


def held_reorderdeep(source):
    # Built-in decaying level; no study-word migration.
    needle = '    held.service_end = long_yield_service_end_ = held_clock();'
    duration = """
    if (held.deep_active)
        held.counts[r7::DeepEpisodeMaxNs] = std::max(held.counts[r7::DeepEpisodeMaxNs],
                                                 held.service_end - held.deep_since);"""
    if duration not in source:
        source = source.replace(needle, needle + duration, 1)
    marker = '    unsigned multiplier = held.deep_multiplier(now);'
    if marker in source:
        return source
    empty_reset = '        if (held.deep_active) { held.end_deep(held.service_end); held.publish(); }\n'
    if empty_reset not in source:
        source = source.replace('    if (!pending()) {\n', '    if (!pending()) {\n' + empty_reset, 1)
    needle = '    unsigned multiplier = deep ? std::min(held.size / r7::kHeldDeep, 4u) : 1;\n'
    assert source.count(needle) == 1
    source = source.replace(needle, marker + '\n')
    return source


def held_reorderbarrier(source):
    source = source.replace('// Decide global scope before looking up membership or scanning child specs.',
        '// Resolve scope before membership lookup or walking held entries.')
    # Keep aggregate barrier counts, and split every barrier drain including shutdown.
    if 'const auto before = held->counts[r7::BarrierAdmissions];' not in source:
        source = source.replace('    if (!held) return;\n    for (unsigned i = 0; i < held->size;)',
            '    if (!held) return;\n    const auto before = held->counts[r7::BarrierAdmissions];\n    for (unsigned i = 0; i < held->size;)', 1)
        needle = '    held->publish();\n}\n\ntemplate <bool Fused>\ntemplate <bool IofusedPrivateQueue>\nvoid ExLoopT<Fused>::held_batch'
        replacement = """    if (reason == r7::BarrierAdmissions)
        held->counts[client ? r7::BarrierConnectionAdmissions : r7::BarrierAllAdmissions] +=
            held->counts[r7::BarrierAdmissions] - before;
"""
        assert source.count(needle) == 1
        source = source.replace(needle, replacement + needle, 1)
    if 'held.barrier_connection.load' in source:
        begin = source.index('template <bool Fused>\ntemplate <bool IofusedPrivateQueue>\nvoid ExLoopT<Fused>::held_admit_special')
        end = source.index('template <bool Fused>\ntemplate <bool IofusedPrivateQueue>\nvoid ExLoopT<Fused>::held_batch', begin)
        source = source[:begin] + source[end:]
        source = source.replace('            held_admit_special<IofusedPrivateQueue>(task);',
            '            held_admit_all<IofusedPrivateQueue>(r7::BarrierAdmissions);', 1)
        begin = source.index('            // The zero study retains the candidate fast path exactly.')
        end = source.index('            ordinary(batch, n); note(); return;', begin)
        source = source[:begin] + source[end:]
    marker = '// Connection barriers never impose an order between unrelated clients.'
    if marker in source:
        return source
    needle = 'template <bool Fused>\ntemplate <bool IofusedPrivateQueue>\nvoid ExLoopT<Fused>::held_batch'
    body = """template <bool Fused>
template <bool IofusedPrivateQueue>
void ExLoopT<Fused>::held_admit_special(const Task& task) {
    // Connection barriers never impose an order between unrelated clients.
    auto& held = *srv_->held_owner(self_->id());
    Client* client = nullptr;
    if (!held.size) return;
#ifdef TOMO_HELD_UNIT
    ++held_test_barrier_classifications_;
#endif
    // Resolve scope before membership lookup or walking held entries.
    if (task.client && task.op_id != UINT64_MAX) {
        constexpr uint32_t global = CmdFlags::Admin | CmdFlags::AllShards |
            CmdFlags::ConfigRoute | CmdFlags::PubSub | CmdFlags::FlipAsync;
        const bool tagged = multi_task_tagged(task);
        const auto* spec = tagged ? nullptr : task.client->rob().at(task.op_id).spec;
        const bool connection = tagged ? multi_task_connection_barrier(task) :
            spec && !(spec->flags & global);
        if (connection) {
            if (!held.contains(task.client)) {
                ++held.counts[r7::BarrierEmptySpecials];
                return;
            }
            client = task.client;
        }
    }
#if defined(TOMO_HELD_REMOVE_CONNECTION_BARRIER)
    if (client) return;
#endif
#if defined(TOMO_HELD_REMOVE_ALL_BARRIER)
    if (!client) return;
#endif
    held_admit_all<IofusedPrivateQueue>(r7::BarrierAdmissions, client);
}

"""
    assert source.count(needle) == 1
    source = source.replace(needle, body + needle, 1)
    old = '            held_admit_all<IofusedPrivateQueue>(r7::BarrierAdmissions);\n            ordinary(&task, 1);'
    assert source.count(old) == 1
    source = source.replace(old, '            held_admit_special<IofusedPrivateQueue>(task);\n            ordinary(&task, 1);', 1)
    return source


def held_ordering(source):
    """Author the linked admission and snapshot deferral fixes; never hand-edit runtime."""
    source = source.replace('void ExLoopT<Fused>::held_admit_one(unsigned at, r7::HeldCounter reason) {',
        'void ExLoopT<Fused>::held_admit_one(unsigned at, r7::HeldCounter reason, bool slot) {')
    source = source.replace('    const auto entry = held.take(at);',
        '    const auto entry = slot ? held.take_slot(at) : held.take(at);')
    old = '    if (snapshot_owner_state_ != SnapshotOwnerState::None)\n        schedule_snapshot_task<IofusedPrivateQueue>(entry.task);'
    new = '''    if (!ordered_deferred_.empty()
#ifdef TOMO_HELD_UNIT
        && held_test_control_ != 30
#endif
    ) {
        ordered_deferred_.push_back(entry.task);
        ++held.counts[r7::OrderedAdmissions];
    } else if (snapshot_owner_state_ != SnapshotOwnerState::None)
        schedule_snapshot_task<IofusedPrivateQueue>(entry.task);'''
    source = source.replace(old, new)
    old = '''    for (unsigned i = 0; i < held->size;) {
        if (!client || held->entry(i).task.client == client) held_admit_one<IofusedPrivateQueue>(i, reason);
        else ++i;
    }'''
    new = '''    while (held->size && (!client || held->contains(client))) {
#ifdef TOMO_HELD_UNIT
        if (client && held_test_control_ == 32) {
            unsigned i = held->head;
            while (held->queue[i].task.client != client) {
                ++held->counts[r7::AdmissionTouches]; i = held->queue[i].next;
            }
            held_admit_one<IofusedPrivateQueue>(i, reason, true);
            continue;
        }
#endif
        if (client) held_admit_one<IofusedPrivateQueue>(held->first(client), reason, true);
        else held_admit_one<IofusedPrivateQueue>(0, reason);
    }'''
    return source.replace(old, new)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--write', action='store_true')
    parser.add_argument('destination', nargs='?', choices=['-'], help='regenerate in place')
    args = parser.parse_args()
    bodies, declarations = envelopes()
    # The small authored drain prefix is also owned by this generator for the learning hook.
    path = ROOT / 'src/core/reorder.cc'
    source = path.read_text()
    upgraded = held_revision10(source if '// Revision 10 admission window' in source or '// Revision 13: constant batch decision' in source else held_revision9(source))
    if upgraded != source:
        if not args.write: raise ValueError("stale held runtime prefix")
        path.write_text(upgraded)
        source = upgraded
    before_capacity = source
    # Revision 16: remove the armed-only early entry, including its S accounting.
    start = source.find('    // Match ordinary service: entry time belongs to S, never to the deep Q budget.')
    if start != -1:
        end = source.index('    bool deep =', start)
        source = source[:start] + """    // Armed held units and continuations share one budget: no early kernel entry.
    // At 70% load the extra entry raised busy share 72->77% and GET p99
    // 0.69-0.79->0.79-3.58 ms; leave submission to the ordinary IO phase.
    (void)prepared;
#ifdef TOMO_SIGNALACCT_WITNESS
    (void)submitted; (void)witness;
#endif
""" + source[end:]
        source = source.replace('now - held.service_end + early_ns', 'now - held.service_end')
    source = source.replace('if (held.size == r7::kHeldCap) {\n                ++held.counts[r7::HeldFull];',
                            'if (!held.make_room()) {')
    source = source.replace('    if (!pending()) return 0;',
                            '    if (!pending()) { held.release_empty(); held.publish(); return 0; }', 1)
    source = source.replace('    if (!pending()) { held.release_empty(); held.publish(); return 0; }',
                            '    if (!pending()) {\n        if (held.capacity > r7::kHeldCap) { held.release_empty(); held.publish(); }\n        return 0;\n    }')
    source = source.replace('    if (deep) held.counts[r7::DeepUnits] += service.slices;',
                            '    held.release_empty();\n    if (deep) held.counts[r7::DeepUnits] += service.slices;', 1) if '    held.release_empty();\n    if (deep)' not in source else source
    upgraded = source.replace('else if (learning_) learn_exec_batch_prefetched<IofusedPrivateQueue>(&entry.task, 1);\n    else exec_batch_prefetched<IofusedPrivateQueue>(&entry.task, 1);',
                              'else learn_exec_batch_prefetched<IofusedPrivateQueue>(&entry.task, 1);')
    upgraded = upgraded.replace('if (learning_) learn_exec_batch_prefetched<IofusedPrivateQueue>(tasks, count);\n        else exec_batch_prefetched<IofusedPrivateQueue>(tasks, count);',
                                'learn_exec_batch_prefetched<IofusedPrivateQueue>(tasks, count);')
    upgraded = upgraded.replace('if (learning_) learn_long_yield_rotation(false, true);\n                else long_yield_rotation(false, true);',
                                'learn_long_yield_rotation(false, true);')
    upgraded = held_ordering(held_reorderbarrier(held_reorderdeep(held_revision19(upgraded))))
    if upgraded != before_capacity:
        if not args.write: raise ValueError('stale learning/capacity arms')
        path.write_text(upgraded)
    base.update(path, bodies, args.write)
    for owner, filename in [('ExLoopT<Fused>', 'ex_loop.h'), ('IoLoop', 'io_loop.h')]:
        base.update(ROOT / 'src/core' / filename,
                    ''.join('    ' + line + '\n' for line in declarations[owner].splitlines()), args.write)
    # A second emission site instantiates only Strict=true. The definitions are
    # identical to the generated R7 parser/plan; extern templates keep that new
    # code out of the existing reorder.cc compiler budget.
    start = bodies.index('class IoLoop::r7_ReadLocalDemotionPlan {')
    end = bodies.index('\n    };\n', start) + len('\n    };\n')
    strict = ('// GENERATED by tests/r7shadow_sync.py; do not edit.\n' +
              bodies[:bodies.index('class IoLoop::r7_ReadLocalDemotionPlan {')] +
              bodies[start:end] + '\n' + str(cpp.function(cpp.Source(bodies), 'r7_parse_and_dispatch')) + '\n')
    strict = re.sub(r'/\* TOMO_TOOL_BIND [^*]+\*/', '', strict)
    needle = 'TOMO_ASSERT_SALT(scatter_dispatch.barrier || !(spec->flags & CmdFlags::Write), 1);'
    assert strict.count(needle) == 1
    strict = strict.replace(needle, needle.replace(', 1);', ', 2);'))
    strict += '\n' + strict_busy_envelope() + '\n'
    strict_path = ROOT / 'src/core/strict_order_r7.inc'
    if not strict_path.exists() or strict_path.read_text() != strict:
        if not args.write: raise ValueError('stale strict R7 emission envelope')
        strict_path.write_text(strict)
    removal_inventory(ROOT)
    print('R7 shadow production envelopes: current')
