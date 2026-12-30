"""handoffread: the production hand-off tails, compiled against a consumer that acts at once.

`generate` copies each hand-off block VERBATIM out of src/cmd/*.inc (no production hook, no
hand-written copy) and wraps it in a stub context where the consumer takes the strongest legal
action at the instant of publication:

  wake    the retry lane's consumer destroys the state inside the enqueue (`delete`);
  cleanup the last owner task of an ownerless EXEC cleanup destroys the state inside its post;
  nsub    the last post completes the wave, whose completer may rebuild the groups; the state is
          ASan-poisoned at that instant, so any later read of it by the poster is reported.

Each site is also built with -DTOMO_HANDOFFREAD_OLD_ORDER, which restores the exact pre-lane
spelling of that block. The four `wake` sites hand over through one function (multi_post_node), so
there the old order is one of that function: it asks the unit for its IO after the hand-off. `controls` requires every control to fail with the ASan report named
in the site table (a read or write of freed or poisoned memory), and nothing else.

Leak detection is off (ASAN_OPTIONS=detect_leaks=0): the unit proves only the order of reads
around a hand-off, a poisoned state is intentionally not freed, and LeakSanitizer cannot run
under ptrace-restricted sandboxes.

The extracted blocks contain no preprocessor conditionals (checked), so they are the same text
in both server images; one build covers both.
"""
import source_tokens as cpp
import os
import pathlib
import subprocess
import sys

NSUB_NOTE = '// The last post lets the wave complete'
CLEANUP_NOTE = '// The last owner task of an ownerless unit destroys it'


def wake_old(body):
    return body.replace('server.thread(io)', 'server.thread(node.io)')


def nsub_old(var):
    def transform(body):
        old = body.replace('const uint32_t nsub = %s;' % var, '')
        return old.replace('i < nsub;', 'i < %s;' % var)
    return transform


def cleanup_old(body):
    lines = body.split('\n')
    call = '        multi_internal_dispatch_started(state);'
    if call not in lines:
        raise SystemExit('cleanup site: publication call not found')
    lines = [l for l in lines if l != call and not l.strip().startswith('//')]
    out = '\n'.join(lines)
    pop = '        loop.pending_multi_cleanups_.pop_front();'
    return out.replace(pop, call + '\n' + pop)


# name, kind, file, anchor (unique in file), start note, end text after the anchor, old order,
# expected ASan report of the control
SITES = [
    ('multi_execute_tail', 'wake', 'multi_execute.inc',
     '    multi_post_retry(state, owner_thread_id);\n    return MultiTaskResult::Complete;\n}\nreturn MultiTaskResult::Final;',
     None, 'owner_thread_id);', wake_old, ('heap-use-after-free', 'READ of size 4')),
    ('script_escalate_handoff', 'wake', 'script_escalation.inc',
     '    multi_post_node(server, self, &ring, state.owner_io, state.group_attempt()->retry);',
     None, '->retry);', wake_old, ('heap-use-after-free', 'READ of size 4')),
    ('txn_group_retry', 'wake', 'txn_group.inc',
     '    multi_post_node(server, self, &ring, state.owner_io, state.group_attempt()->retry);',
     None, '->retry);', wake_old, ('heap-use-after-free', 'READ of size 4')),
    ('flush_after_decision', 'wake', 'flush.inc',
     '    multi_post_node(server, self, &ring, state.owner_io, state.group_attempt()->retry);',
     None, '->retry);', wake_old, ('heap-use-after-free', 'READ of size 4')),
    ('ownerless_cleanup_dispatch', 'cleanup', 'multi.inc',
     'const Task task = multi_make_task(nullptr, UINT64_MAX, sid, state);',
     CLEANUP_NOTE, 'loop.pending_multi_cleanups_.pop_front();', cleanup_old,
     ('heap-use-after-free', 'WRITE of size 1')),
    ('txn_group_redispatch', 'nsub', 'txn_group.inc',
     'const uint32_t nsub = next->nsub;', NSUB_NOTE, 'std::abort();\n    }',
     nsub_old('next->nsub'), ('use-after-poison', 'READ of size 4')),
    ('script_escalate_redispatch', 'nsub', 'script_escalation.inc',
     'const uint32_t nsub = next->nsub;', NSUB_NOTE, 'std::abort();\n    }',
     nsub_old('next->nsub'), ('use-after-poison', 'READ of size 4')),
    ('flush_redispatch', 'nsub', 'flush.inc',
     'const uint32_t nsub = state.nsub;', NSUB_NOTE,
     'owner.flush_task_notify(self.id(), ring, self.sig());\n    }',
     nsub_old('state.nsub'), ('use-after-poison', 'READ of size 4')),
]


def extract(filename, anchor, note, end_text):
    source = str(cpp.original((pathlib.Path('src/cmd') / filename)))
    if source.count(anchor) != 1:
        raise SystemExit('%s: anchor occurs %d times: %r' % (filename, source.count(anchor), anchor))
    pos = source.index(anchor)
    start = pos if note is None else source.rindex('\n', 0, source.rindex(note, 0, pos)) + 1
    end = source.index(end_text, pos) + len(end_text)
    body = source[start:end]
    if '#if' in body or 'TOMO_SINGLE_DATABASE' in body:
        raise SystemExit('%s: extracted block is image-dependent' % filename)
    return body


def production_function(head):
    source = str(cpp.original(pathlib.Path('src/cmd/multi.inc')))
    if source.count(head) != 1:
        raise SystemExit('multi.inc: not found once: ' + head)
    start = source.index(head)
    return source[start:source.index('\n}\n', start) + 3]


def production_functions():
    post = production_function('void multi_post_node(')
    old = wake_old(post)
    if old == post:
        raise SystemExit('multi_post_node: old-order transform changed nothing')
    return '\n'.join((production_function('void multi_internal_dispatch_started(MultiExecState* state) {'),
                      '#ifdef TOMO_HANDOFFREAD_OLD_ORDER', old, '#else', post, '#endif',
                      production_function('void multi_post_retry(')))


def generate():
    functions, table = [], []
    for index, (name, kind, filename, anchor, note, end_text, old_order, _) in enumerate(SITES):
        body = extract(filename, anchor, note, end_text)
        old = old_order(body)
        if old == body and kind != 'wake':
            raise SystemExit('%s: old-order transform changed nothing' % name)
        functions.append(
            'void site_%d() {  // %s, src/cmd/%s\n    HANDOFF_PRE_%s\n'
            '#ifdef TOMO_HANDOFFREAD_OLD_ORDER\n%s\n#else\n%s\n#endif\n    HANDOFF_POST_%s\n}'
            % (index, name, filename, kind.upper(), old, body, kind.upper()))
        table.append('{"%s", site_%d},' % (name, index))
    template = pathlib.Path('tests/handoffread_unit.cc').read_text()
    out = template.replace('// HANDOFF_PUBLISH_FUNCTION', production_functions())
    out = out.replace('// HANDOFF_SITES', '\n'.join(functions))
    out = out.replace('// HANDOFF_TABLE', '\n'.join(table))
    pathlib.Path('build').mkdir(exist_ok=True)
    pathlib.Path('build/handoffread_generated.cc').write_text(out)


def controls():
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0')
    for name, kind, filename, *_rest in SITES:
        expected = _rest[-1]
        bad = subprocess.run(['./build/handoffread-control-unit', name], capture_output=True,
                             text=True, env=env)
        missing = [text for text in expected if text not in bad.stderr]
        if bad.returncode == 0 or missing or 'handoffread_generated.cc' not in bad.stderr:
            sys.exit('FAIL: control %s did not report %s at the site:\n%s%s'
                     % (name, expected, bad.stdout, bad.stderr))
        print('%s (src/cmd/%s): old order: ASan %s, %s (expected failure)'
              % (name, filename, expected[0], expected[1]))


if __name__ == '__main__':
    generate() if sys.argv[1] == 'generate' else controls()
