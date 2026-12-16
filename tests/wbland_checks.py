#!/usr/bin/env python3
"""Serverless fixed writeback witnesses and strict production mutation controls."""
import argparse
import hashlib
import json
from pathlib import Path
import source_tokens as cpp
import re
import shutil
import subprocess
import sys
import tempfile
import wb_rule_checks as legacy

ROOT = Path(__file__).resolve().parents[1]
POLICY = 'src/core/wb_rule.h'
CASES = ('endpoints', 'exits', 'grammar', 'info')
# Structural witnesses, not snapshots of a historical tree. The clause/path
# tables and their production mutants are the behavioural oracle for defer().
IO = 'src/core/io_loop.h'
R7 = 'src/core/reorder.cc'
FLIP = 'src/cmd/flip_liveness.inc'
WB = 'src/net/wb.h'
DETECTOR_TOKENS = (
    'wb_policy_signals_', 'wb_policy_signal(', 'wb_rule::State', 'wb_policy.pass(',
    'wb_policy.publish(', 'wb_adaptive', 'wb_thread_', 'struct Window', 'struct Published')
RULE_TOKENS = ('now_ns(', 'clock_gettime', 'cfg(', 'new ', 'malloc(', 'make_unique', 'build_arm')
SERVE = 'wb_rule::Phase2::serve<HasTls, kEp, IoLoop, Fused>(*this)'
ARMED_SERVE = SERVE.replace('Phase2::', 'HeldPhase2::')
SERVE_GUARD = '''
    if (!pending_serve_.empty()) {
        AofManager& aof = srv_->aof();
        if (__builtin_expect(aof.configured(), false)) {
            if (!aof_gate_target_) aof_gate_target_ = aof.posted_sequence();
            if (!aof.reply_gate_ready(aof_gate_target_)) {
                aof.register_send_gate_wait(self_->id());
                return work;
            }
        }
        aof_gate_target_ = 0;
    } else {
        aof_gate_target_ = 0;
    }
    if (__builtin_expect(strict_order_, false))
        return work + strict_serve<HasTls, kEp, Fused>();
    return work + ''' + SERVE + ';'
BACKSTOP = 'if (backstop_pass_ && !c->serve_pending()) enqueue_serve(c);'
IDLE = '''const bool done = c->rob().quiesced() && !more_input && !stuck &&
                        !c->serve_pending() && c->nothing_to_write() && !tls_output;'''
BUFFER = 'SmallBuf<kWbufInline>& fb = c->fill_buf();'
IDLE_GRACE = '''if (wb_config_.policy == 1) wb_idle.observe(pass_ns, wb_clock_.completed);
if constexpr (!Fused) {
    if (!did && wb_config_.policy == 1 && !pending_serve_.empty() && wb_idle.active(pass_ns)) did = 1;
}'''
IDLE_PARK = 'if (wb_config_.policy == 1) wb_idle.park();'
# Every other occurrence of a watched name is existing non-policy plumbing.
# Scope each small fragment to its owning method and require its exact count;
# never exempt an entire method from the remaining-reference scan.
PLUMBING = (
    ('run_loop', 'wb_rule::IdleWindow wb_idle;', 1),
    ('run_loop', 'wb_rule::LatencyWindow wb_latency;', 1),
    ('run_loop', 'wb_clock_.latency = nullptr;', 1),
    ('run_loop', 'const unsigned wait_ms = idle_timeout_ms(idle.start_ns() / 1000);', 1),
    ('run_loop', IDLE_GRACE, 1),
    ('run_loop', 'Span idle(sig.idle_ns);' + IDLE_PARK, 1),
    ('', 'friend struct wb_rule::Phase2;', 1),
    ('', 'friend struct wb_rule::HeldPhase2;', 1),
    ('', 'wb_rule::Settings wb_config_;', 1),
    ('', 'wb_rule::PassClock wb_clock_;', 1),
    ('run_loop', '''wb_clock_ = {pass_ns / 1000, wb_groups ? uint16_t{0} : wb_latency.bound_us(), false, UINT32_MAX,
                         wb_config_.policy == 1 && wb_config_.complete_wait_us < 0 ? &wb_latency : nullptr};''', 1),
    ('idle_timeout_ms', '''return wb_clock_.park_timeout_ms(
            deadline > now_ms ? static_cast<unsigned>(deadline - now_ms) : 0,
            now_us - wb_clock_.now_us);''', 1),
    ('collect_retire_work', 'if (n) wb_clock_.completed = true;', 1),
    ('init', 'cache_writeback_config();', 1),
    ('', 'void cache_writeback_config() {', 1),
    ('', 'bool wb_group_policy() const { return wb_config_.policy == 2; }', 1),
    ('run_loop', 'const bool wb_busy_ready = wb_groups && wb_groups->busy_changed();', 1),
    ('', 'void wb_note_reason(wb_rule::Reason reason) {', 1),
    ('wb_note_reason', '''auto& counter = srv_->wb_byte_row(self_->id()).reasons[static_cast<unsigned>(reason)];
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);''', 1),
    ('cache_writeback_config', '''wb_config_ = {static_cast<uint8_t>(srv_->cfg().wb_policy),
                      static_cast<uint8_t>(srv_->cfg().wb_small_pipe),
                      srv_->cfg().wb_complete_wait_us};''', 1),
    ('', 'std::deque<Client*> pending_serve_;', 1),
    ('r7_held_io_busy', '''return g_ring_epoll_mode || receive_work_pending_ || !capacity_waiters_.empty() ||
               !pending_serve_.empty() || ring_.buffered_completion_ready() ||
               ring_.completion_service_needed();''', 1),
    ('flip_io_drained', '''if (!pending_serve_.empty() || !pending_releases_.empty() ||
        !pending_handoffs_.empty() || !flip_timers_drained() ||
        !client_migrations_.empty() || !epoll_closes_.empty() ||
        !dead_next_.empty() || !dead_ready_.empty() ||
        !multi_deferred_.empty() || !pending_multi_cleanups_.empty() ||
        !pubsub_notification_chains_.empty() || !self_->io_inbound_quiesced() ||
        srv_->pubsub_inflight() != 0 || srv_->pubsub_pending() != 0) return false;''', 1),
    ('parse_and_dispatch', BUFFER, 2),
    ('parse_and_dispatch', 'op->wb_dispatch_us = wb_clock_.now_us; op->wb_latency_sample = false;', 1),
    ('parse_and_dispatch', '''op->wb_latency_sample = wb_config_.policy == 1 && wb_config_.complete_wait_us < 0 &&
                command_length_class(*spec) != CommandLengthClass::Long;''', 1),
    ('flush_ready', BACKSTOP, 1), ('flush_ready', IDLE, 1),
    ('visit_active_rotating', BACKSTOP, 1), ('visit_active_rotating', IDLE, 1),
    ('enqueue_serve', '''if (c->wb_dormant()) {
        srv_->wb_group_thread(self_->id())->wake(*c);
        pending_serve_.push_back(c); return; }''', 1),
    ('enqueue_serve', '''if (c->serve_pending()) return;
        c->set_serve_pending(true); pending_serve_.push_back(c);''', 1),
    ('reap_dead', '''if (c->serve_pending() || c->send_inflight() || c->recv_armed()) {
        dead_ready_[keep++] = c; continue; }''', 1),
)
R7_PLUMBING = (
    ('r7_run_loop', 'wb_rule::IdleWindow wb_idle;', 1),
    ('r7_run_loop', 'wb_rule::LatencyWindow wb_latency;', 1),
    ('r7_run_loop', 'wb_clock_.latency = nullptr;', 1),
    ('r7_run_loop', 'const bool wb_busy_ready = wb_groups && wb_groups->busy_changed();', 1),
    ('r7_run_loop', 'const unsigned wait_ms = idle_timeout_ms(idle.start_ns() / 1000);', 1),
    ('r7_run_loop', '''wb_clock_ = {pass_ns / 1000, wb_groups ? uint16_t{0} : wb_latency.bound_us(), false, UINT32_MAX,
                         wb_config_.policy == 1 && wb_config_.complete_wait_us < 0 ? &wb_latency : nullptr};''', 1),
    ('r7_run_loop', IDLE_GRACE, 1),
    ('r7_run_loop', 'Span idle(sig.idle_ns);' + IDLE_PARK, 1),
    ('r7_parse_and_dispatch', BUFFER, 2),
    ('r7_parse_and_dispatch', 'op->wb_dispatch_us = wb_clock_.now_us; op->wb_latency_sample = false;', 1),
    ('r7_parse_and_dispatch', '''op->wb_latency_sample = wb_config_.policy == 1 && wb_config_.complete_wait_us < 0 &&
                command_length_class(*spec) != CommandLengthClass::Long;''', 1),
    ('r7_flush_ready', BACKSTOP, 1), ('r7_flush_ready', IDLE, 1),
    ('r7_visit_active_rotating', BACKSTOP, 1), ('r7_visit_active_rotating', IDLE, 1),
)
# FLIP's cold helper owns the existing serve pin while a socket may move.
# Keep every occurrence anchored, including the coordinator's pre-commit fence;
# moving that code out of IoLoop is not an exemption from the policy envelope.
FLIP_PLUMBING = (
    ('flip_output_hold', '''if (client->send_inflight() || client->serve_pending()) std::abort();
        client->set_serve_pending(true);''', 1),
    ('flip_output_plan', '''client->set_serve_pending(false); enqueue_serve(client);''', 1),
    ('flip_output_release', '''client->set_serve_pending(false); enqueue_serve(client);''', 1),
    ('flip_output_adopt', '''if (!client->serve_pending()) return;''', 1),
    ('flip_output_adopt', '''client->set_serve_pending(false); enqueue_serve(client);''', 1),
    ('flip_output_unhold', '''client->set_serve_pending(false); enqueue_serve(client);''', 1),
    ('flip_client_drained', '''if (coordinator)
        return client->rob().in_flight() == 1 &&
               (stays || (post ? !client->flip_borrowed_output() :
                !client->send_inflight() && (!client->serve_pending() || client->wb_dormant()) &&
                client->nothing_to_write()));''', 1),
)


def cpp_tokens(text):
    return cpp.tokens(text)


def occurrences(code, part):
    return [i for i in range(len(code) - len(part) + 1)
            if code[i] == part[0] and code[i:i+len(part)] == part]


def method_span(code, name):
    # Only definitions: calls/declarations have no opening brace after their
    # parameter list. Current witnesses have no constructor/initializer syntax.
    starts = []
    for i in occurrences(code, (name, '(')):
        j, depth = i + 2, 1
        while j < len(code) and depth:
            depth += (code[j] == '(') - (code[j] == ')')
            j += 1
        if j < len(code) and code[j] == 'const': j += 1
        if j < len(code) and code[j] == '{': starts.append(j)
    assert len(starts) == 1, f'{name}: expected one method definition'
    start, depth = starts[0] + 1, 1
    for end in range(start, len(code)):
        depth += (code[end] == '{') - (code[end] == '}')
        if not depth: return start, end
    raise AssertionError(f'{name}: unclosed method')


def no_tokens(path, text, banned):
    code = cpp_tokens(text)
    for token in banned:
        assert not occurrences(code, cpp_tokens(token)), f'{path}: banned token {token.strip()}'


def envelope(path, expected_calls, plumbing, guarded):
    text = cpp.read(ROOT / path)
    code = cpp_tokens(text)
    calls = []
    for i in sorted(occurrences(code, cpp_tokens('wb_rule::Phase2::')) +
                    occurrences(code, cpp_tokens('wb_rule::HeldPhase2::'))):
        j = i + 4
        while j < len(code) and code[j] not in ('(', ';', '{', '}'): j += 1
        assert j < len(code) and code[j] == '(', f'{path}: malformed Phase2 call'
        depth, end = 1, j + 1
        while end < len(code) and depth:
            depth += (code[end] == '(') - (code[end] == ')')
            end += 1
        assert not depth, f'{path}: unclosed Phase2 call'
        calls.append(code[i:end])
    assert sorted(calls) == sorted(cpp_tokens(c) for c in expected_calls), f'{path}: Phase2 call set (count/arguments)'
    covered = set()

    def claim(method, fragment, count=1, tail=False):
        start, end = method_span(code, method) if method else (0, len(code))
        part = cpp_tokens(fragment)
        hits = occurrences(code[start:end], part)
        assert len(hits) == count, f'{path}: {method or "declaration"} anchored writeback site'
        if tail:
            assert start + hits[0] + len(part) == end, f'{path}: {method} writeback guard/call tail'
        for hit in hits:
            covered.update(range(start + hit, start + hit + len(part)))

    for method, guard in guarded: claim(method, guard, tail=True)
    for method, fragment, count in plumbing: claim(method, fragment, count)
    for i, token in enumerate(code):
        watched = (any(name in token for name in ('pending_serve_', 'serve_pending', 'kWbufInline', 'kPolicyFraction', 'wb_config_', 'wb_small_pipe', 'wb_complete_wait_us', 'wb_clock_', 'wb_latency', 'wb_dispatch_us', 'wb_latency_sample', 'cache_writeback_config'))
                   if re.fullmatch(r'\w+', token) else False)
        watched |= code[i:i+2] in (('wb_rule', '::'), ('defer', '('))
        assert not watched or i in covered, f'{path}: unanchored writeback reference {token}'
    # IO has legitimate clocks/allocation in accept, TLS, slowlog and timers.
    # Ban them throughout the WB methods, not those unrelated owner duties.
    methods = ('flush_ready', 'visit_active_rotating', 'enqueue_serve') if path == IO else (
        'r7_flush_ready', 'r7_visit_active_rotating') if path == R7 else ()
    for method in methods:
        start, end = method_span(code, method)
        no_tokens(f'{path}:{method}', ' '.join(code[start:end]), RULE_TOKENS)
    if path == WB: no_tokens(path, ' '.join(code), RULE_TOKENS)
# Change actual production code, keep the oracle. Exact assertion + exit 1 required.
MUTANTS = {
    'flushall': ('endpoints', 'zero serves every prefix',
                 'if (policy == 0) return verdict(Reason::Other);', 'if (policy == 0) policy = 1;'),
    'half': ('endpoints', 'policy one is exact bounded hybrid',
             'std::ratio<1, 2>', 'std::ratio<1, 1>'),
    'empty': ('exits', 'nothing in flight exits under half rule',
              'if (n <= 1) return verdict(Reason::Single);', 'if (n == 0) return true; if (n == 1) return false;'),
    'large-limit': ('exits', '16384 bytes open half pipe',
                    'if (bytes >= kWbLargeBytes) return verdict(Reason::Large);',
                    '/* removed large escape */'),
    'byte-limit': ('exits', '512 bytes open half pipe',
                   'if (!complete && units >= kWbufInline) return verdict(Reason::Units);', '/* removed unit escape */'),
}


def emit(name, output):
    _, _, old, new = MUTANTS[name]
    # Each escape has its own exact production mutation site.
    legacy.MUTANTS[name] = ('clauses', POLICY, old, new, '', '')
    legacy.emit(name, output)


def source():
    for path in (POLICY, 'src/core/server.h', WB, IO, R7, FLIP):
        no_tokens(path, cpp.read(ROOT / path), DETECTOR_TOKENS)
    no_tokens(POLICY, cpp.read(ROOT / POLICY), RULE_TOKENS)
    envelope(WB, (), (), ())
    envelope(IO, (SERVE,), PLUMBING, (('flush_ready', SERVE_GUARD),))
    import r7shadow_sync
    r7shadow_sync.ROOT = ROOT
    armed_phase = cpp.function(r7shadow_sync.envelopes()[0], 'serve')
    envelope(R7, (ARMED_SERVE,), (*R7_PLUMBING, ('', armed_phase, 1)),
             (('r7_flush_ready', SERVE_GUARD.replace(SERVE, ARMED_SERVE).replace(
                 'strict_serve<HasTls, kEp, Fused>()', 'strict_serve<HasTls, kEp, Fused, true>()')),))
    envelope(FLIP, (), FLIP_PLUMBING, ())
    subprocess.run([sys.executable, '-B', 'tests/r7shadow_sync.py'], cwd=ROOT, check=True)
    print('PASS wbland source: anchored calls/guards, no stray policy references or detector, R7 parity')


# These controls exercise the checker itself in copied, disposable source trees.
# A positive unrelated edit must still run R7 parity. No source tree under test
# (in particular --root pointing at another lane) is modified.
SOURCE_CONTROLS = {
    'io-strict-guard': (IO, 'return work + strict_serve<HasTls, kEp, Fused>();',
                        'return work;', f'{IO}: flush_ready anchored writeback site'),
    'r7-strict-shape': (R7, 'strict_serve<HasTls, kEp, Fused, true>()',
                        'strict_serve<HasTls, kEp, Fused, false>()',
                        f'{R7}: r7_flush_ready anchored writeback site'),
    'io-deadline-park': (IO, 'now_us - wb_clock_.now_us);', '0);',
                         f'{IO}: idle_timeout_ms anchored writeback site'),
    'r7-deadline-park': (R7, 'const unsigned wait_ms = idle_timeout_ms(idle.start_ns() / 1000);', 'const unsigned wait_ms = 50;',
                         f'{R7}: r7_run_loop anchored writeback site'),
    'flip-hold-send-fence': (FLIP,
        'if (client->send_inflight() || client->serve_pending()) std::abort();',
        'if (client->serve_pending()) std::abort();',
        f'{FLIP}: flip_output_hold anchored writeback site'),
    'flip-adopt-pin': (FLIP, 'if (!client->serve_pending()) return;', '',
        f'{FLIP}: flip_output_adopt anchored writeback site'),
    'flip-coordinator-fence': (FLIP,
        '!client->send_inflight() && (!client->serve_pending() || client->wb_dormant()) && client->nothing_to_write()',
        '!client->send_inflight() && client->nothing_to_write()',
        f'{FLIP}: flip_client_drained anchored writeback site'),
    'flip-stray-rule': (FLIP, 'void IoLoop::flip_output_release() {',
        'void IoLoop::flip_output_release() { wb_rule::defer(*flip_client_);',
        f'{FLIP}: unanchored writeback reference wb_rule'),
    'io-dispatch-stamp': (IO, 'op->wb_dispatch_us = wb_clock_.now_us;', '',
                          f'{IO}: parse_and_dispatch anchored writeback site'),
    'r7-dispatch-stamp': (R7, 'op->wb_dispatch_us = wb_clock_.now_us;', '',
                          f'{R7}: r7_parse_and_dispatch anchored writeback site'),
    'io-latency-class': (IO, 'command_length_class(*spec) != CommandLengthClass::Long;', 'true;',
                         f'{IO}: parse_and_dispatch anchored writeback site'),
    'io-grace-disabled': (IO, 'if (wb_config_.policy == 1) wb_idle.observe', 'wb_idle.observe',
                          f'{IO}: run_loop anchored writeback site'),
    'io-grace-disabled-active': (IO, '!did && wb_config_.policy == 1 && !pending_serve_.empty()',
                                 '!did && !pending_serve_.empty()',
                                 f'{IO}: run_loop anchored writeback site'),
    'io-park-disabled': (IO, IDLE_PARK,
                         'if constexpr (!Fused) wb_idle.park();',
                         f'{IO}: run_loop anchored writeback site'),
    'io-park-fused': (IO, IDLE_PARK, 'if constexpr (!Fused) { if (wb_config_.policy == 1) wb_idle.park(); }',
                      f'{IO}: run_loop anchored writeback site'),
    'r7-grace-disabled': (R7, 'if (wb_config_.policy == 1) wb_idle.observe', 'wb_idle.observe',
                          f'{R7}: r7_run_loop anchored writeback site'),
    'io-grace-unbounded': (IO, 'wb_idle.active(pass_ns)', 'true',
                           f'{IO}: run_loop anchored writeback site'),
    'io-grace-false-completion': (IO, 'wb_idle.observe(pass_ns, wb_clock_.completed);',
                                 'wb_idle.observe(pass_ns, true);',
                                 f'{IO}: run_loop anchored writeback site'),
    'io-grace-park': (IO, 'wb_idle.park();', '/* park boundary removed */',
                      f'{IO}: run_loop anchored writeback site'),
    'io-cache-value': (IO, 'static_cast<uint8_t>(srv_->cfg().wb_small_pipe)', 'uint8_t{16}',
                       f'{IO}: cache_writeback_config anchored writeback site'),
    'io-cache-reload': (IO, 'uint32_t flush_ready() {', 'uint32_t flush_ready() { cache_writeback_config();',
                        f'{IO}: unanchored writeback reference cache_writeback_config'),
    'rule-config-read': (POLICY, 'int policy = cfg.policy;', 'int policy = loop.srv_->cfg().wb_policy;',
                         f'{POLICY}: banned token cfg('),
    'reorder-arguments': (R7, ARMED_SERVE, ARMED_SERVE.replace('Fused>', 'true>'),
                          f'{R7}: Phase2 call set (count/arguments)'),
    'reorder-unrelated': (R7, '', '\n// Unrelated boot-banner documentation edit.\n', None),
    'io-extra-call': (IO, 'return work + ' + SERVE + ';', SERVE + '; return work + ' + SERVE + ';',
                      f'{IO}: Phase2 call set (count/arguments)'),
    'rule-detector': (POLICY, '', '\nstruct Window {};\n', f'{POLICY}: banned token struct Window'),
    'reorder-guard': (R7, 'if (!pending_serve_.empty()) {', 'if (pending_serve_.empty()) {',
                       f'{R7}: r7_flush_ready anchored writeback site'),
    'held-io-busy': (IO, '!pending_serve_.empty() || ring_.buffered_completion_ready()',
                     'pending_serve_.empty() || ring_.buffered_completion_ready()',
                     f'{IO}: r7_held_io_busy anchored writeback site'),
    'io-stray-rule': (IO, 'void enqueue_serve(Client* c) {',
                      'void enqueue_serve(Client* c) { wb_rule::defer(*c);',
                      f'{IO}: unanchored writeback reference wb_rule'),
    'rule-clock': (POLICY, 'if (policy == 0) return verdict(Reason::Other);',
                   '(void)now_ns(); if (policy == 0) return false;', f'{POLICY}: banned token now_ns('),
    'rule-allocation': (POLICY, 'char line[384];', 'char line[384]; (void)new char;',
                        f'{POLICY}: banned token new'),
    'io-clock': (IO, 'uint32_t flush_ready() {', 'uint32_t flush_ready() { (void)now_ns();',
                 f'{IO}:flush_ready: banned token now_ns('),
    'engine-clock': (WB, '', '\ninline auto wbland_clock() { return now_ns(); }\n',
                     f'{WB}: banned token now_ns('),
    'rule-equivalent': (POLICY, 'if (n <= 1) return verdict(Reason::Single);', 'if (n < 2) return false;', None),
}


def source_controls(work):
    rows = []
    # ex_long_yield.inc: the generator reads it since the armed service took the early kernel
    # entry from the ordinary long-command service (the overlay must hold every generator input)
    inputs = (POLICY, WB, IO, R7, FLIP, 'src/core/server.h', 'src/core/ex_loop.h', 'src/core/ex_long_yield.inc',
              'src/core/script_busy.inc', 'src/core/strict_order_r7.inc',
              'src/core/genthread.cc', 'tests/r7shadow_sync.py', 'tools/reorder_sync.py', 'tools/source_tokens.py', 'tests/source_tokens.py', 'tools/source_anchors.json')
    with tempfile.TemporaryDirectory(prefix='wbland-source-', dir=work) as temporary:
        overlay = Path(temporary)
        for path in inputs:
            target = overlay/path
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT/path, target)
        for name, (path, old, new, assertion) in SOURCE_CONTROLS.items():
            original = cpp.read(ROOT / path)
            if old:
                assert original.count(old) == 1, f'{name}: source mutation site changed'
                changed = original.replace(old, new)
            else:
                changed = original + new
            (overlay/path).write_text(changed)
            r = subprocess.run([sys.executable, '-B', str(Path(__file__).resolve()),
                                '--root', str(overlay), 'source'],
                               capture_output=True, text=True, timeout=60)
            expected = 1 if assertion else 0
            marker = f'FAIL wbland source: {assertion}' if assertion else 'PASS wbland source:'
            ok = r.returncode == expected and marker in r.stdout + r.stderr
            rows.append(dict(case='source-' + name, source=path,
                             source_sha256=hashlib.sha256(changed.encode()).hexdigest(),
                             expected_exit=expected, exit=r.returncode, required=marker,
                             passed=ok, stdout=r.stdout, stderr=r.stderr))
            print(f'{"PASS" if ok else "FAIL"} clauses source/{name} exit={r.returncode}', flush=True)
            if not ok: print(r.stdout + r.stderr, flush=True)
            (overlay/path).write_text(original)
    return rows


def check(group, build, proofs=None):
    proofs = proofs or build/f'wbland-{group}-proofs.json'
    proofs.parent.mkdir(parents=True, exist_ok=True)
    rows = []
    def run(binary, case, assertion=None, extra=(), prefix='wbland'):
        r = subprocess.run([str(binary), case, *extra], capture_output=True, text=True, timeout=60)
        marker = f'FAIL {prefix} {case}: {assertion}' if assertion else f'PASS {prefix} {case}'
        ok = r.returncode == (1 if assertion else 0) and marker in r.stdout+r.stderr
        rows.append(dict(binary=str(binary.relative_to(ROOT) if binary.is_relative_to(ROOT) else binary),
                         sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                         case=case, extra=extra, expected_exit=1 if assertion else 0, exit=r.returncode,
                         required=marker, passed=ok, stdout=r.stdout, stderr=r.stderr))
        print(f'{"PASS" if ok else "FAIL"} {group} {binary.parent.name}/{binary.name} {case} {" ".join(extra)}', flush=True)
        if not ok: print(r.stdout+r.stderr, flush=True)
    for ns in ('', 'db0-'):
        if group == 'clauses':
            for case in CASES: run(build/f'wbland-{ns}unit', case)
            for case in ('fastpath', 'fraction', 'staged', 'submitted', 'bytes', 'holes', 'markers', 'codes', 'acquire'):
                run(build/f'wbland-{ns}clause-unit', case, prefix='wb-rule')
            for case in ('table', 'exits', 'knobs'):
                run(build/f'wb-rule-{ns}completion-unit', case, prefix='wb-completion')
        else:
            for case in ('lifetime-serve', 'knob-lifetime-serve'):
                run(build/f'wb-rule-{ns}completion-unit', case, prefix='wb-completion')
            binary = build/f'wb-rule-{ns}phase-unit'
            for extra in ((), ('r7',)): run(binary, 'wbland-fused', extra=extra, prefix='wb-rule')
            for extra in ((),):
                for case in ('wbland-split',):
                    run(binary, case, extra=extra, prefix='wb-rule')
    for name, (kind, _, _, _, case, assertion) in legacy.MUTANTS.items():
        if kind == 'completion' and (case in ('table', 'knobs', 'exits')) == (group == 'clauses'):
            for ns in ('', 'db0-'):
                run(build/'wb-rule-completion-controls'/name/f'{ns}unit',
                    case, assertion, prefix='wb-completion')
    if group == 'clauses':
        for name, (case, assertion, _, _) in MUTANTS.items():
            run(build/'wbland-controls'/name/'unit', case, assertion)
        source()
        # Same original clause deletions compiled through the runtime policy read.
        for name, (kind, _, _, _, case, assertion) in legacy.MUTANTS.items():
            if kind == 'policy': run(build/'wbland-clause-controls'/name/'unit', case, assertion, prefix='wb-rule')
        rows.extend(source_controls(proofs.parent))
    else:
        # Real schedules must notice when knob selection is bypassed or ignored.
        for name, case, assertion in (
            ('split-policy', 'wbland-fused', 'wb-policy exact retirement in every physical schedule'),
            ('split-policy', 'wbland-split', 'wb-policy exact retirement in every physical schedule')):
            # R7 is linked separately: a header overlay mutates FIFO only.
            for extra in ((),):
                run(build/'wb-rule-controls'/name/'unit', case, assertion, extra, prefix='wb-rule')
    proofs.write_text(json.dumps(rows, indent=2)+'\n')
    if not all(r['passed'] for r in rows): raise SystemExit(1)
    print(f'PASS wbland {group}: {len(rows)}/{len(rows)} strict outcomes')


if __name__ == '__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--root', type=Path, default=ROOT, help='source tree to check (read-only)')
    sub=p.add_subparsers(dest='action', required=True)
    e=sub.add_parser('emit'); e.add_argument('name', choices=MUTANTS); e.add_argument('output', type=Path)
    c=sub.add_parser('check'); c.add_argument('group', choices=('clauses', 'paths'))
    c.add_argument('--build', type=Path, help='unit binaries; default ROOT/build')
    c.add_argument('--proofs', type=Path, help='receipt path; default BUILD/wbland-GROUP-proofs.json')
    sub.add_parser('source'); a=p.parse_args()
    ROOT = a.root.resolve()
    legacy.ROOT = ROOT
    try:
        if a.action == 'emit': emit(a.name, a.output)
        elif a.action == 'source': source()
        else: check(a.group, (a.build or ROOT/'build').resolve(), a.proofs)
    except AssertionError as error:
        print(f'FAIL wbland {a.action}: {error}', file=sys.stderr)
        raise SystemExit(1)
