#!/usr/bin/env python3
"""Check/regenerate the isolated armed IO call graph; never execute a server.

This supersedes tools/reorder_sync.py for this change: shadow dispatch must cover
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


# Source templates contain C++, including all policy differences. The
# generator only binds marked ranges, qualifies members and emits copies.
MARK = re.compile(r'/\* TOMO_TOOL_(R7|END) (\w+) \*/')
ORIGINAL = '/* TOMO_TOOL_ORIGINAL */'


def render(source, templates):
    stack = []
    out = ''
    last = 0
    for token in cpp.LEXER.finditer(source):
        if token.lastgroup != 'comment' or not (m := MARK.fullmatch(token[0])):
            continue
        kind, name = m.groups()
        out += source[last:token.start()]
        last = token.end()
        if kind == 'R7':
            stack.append((name, out))
            out = ''
            continue
        if not stack or stack[-1][0] != name:
            raise ValueError(f'misnested R7 site {name}')
        _, prefix = stack.pop()
        template = templates[name]
        # Formatting can put space on either side of a marker, or wrap
        # the expression onto its own line. Only trim the insertion seam.
        if ORIGINAL in template:
            left, right = template.split(ORIGINAL)
            if out.startswith('\n'):
                left = left.rstrip(' \t')
            if right.startswith('\n'):
                out = out.rstrip(' \t')
            out = left + out + right
        else:
            out = template
        out = prefix + out
    if stack:
        raise ValueError(f'unclosed R7 site {stack[-1][0]}')
    return out + source[last:]


def inputs(root):
    result = {}
    for path in [root / 'src/core/reorder_sites.r7']:
        text = path.read_text()
        pattern = re.compile(r'/\* TOMO_TOOL_R7 (\w+) \*/\n(.*?)\n/\* TOMO_TOOL_END \1 \*/\n', re.S)
        at = 0
        while at < len(text):
            match = pattern.match(text, at)
            if not match or match[1] in result or match[2].count(ORIGINAL) > 1:
                raise ValueError(f'{path}: missing or duplicate template at byte {at}')
            result[match[1]] = match[2]
            at = match.end()
    return result


def marker_inventory(root):
    """Bind physical markers to their neighbouring tokens, not line numbers.

    The name after a BIND may change. The stable name and the syntax of
    the declaration or call remain part of the contract.
    """
    rows = []
    for path in sorted((root / 'src').rglob('*')):
        if path.suffix not in ('.inc', '.h', '.cc', '.r7'):
            continue
        source = path.read_text()
        if 'TOMO_TOOL_' not in source:
            continue
        sites = []
        code = []
        aliases = {new: old for old, new in cpp.bindings(source).items()}
        for token in cpp.LEXER.finditer(source):
            if token.lastgroup == 'comment':
                if token[0] == ORIGINAL:
                    sites.append((len(code), 'TOMO_TOOL_ORIGINAL'))
                elif re.fullmatch(r'/\*\s*TOMO_TOOL_(?:BIND|FUNCTION|ANCHOR|R7|END)\s+[^*]+\*/', token[0]):
                    sites.append((len(code), token[0][2:-2].strip()))
            elif token.lastgroup != 'space':
                code.append(aliases.get(token[0], token[0]))
        for i, label in sites:
            # Keep template bodies editable. A splice is a real site too:
            # moving it within one template changes the ordering of effects.
            boundary = path.suffix == '.r7' and label != 'TOMO_TOOL_ORIGINAL'
            anchor = '' if boundary else ' '.join(code[max(i-2, 0):i] + ['|'] + code[i:i+3])
            rows.append(f'{path.relative_to(root)}\t{label}\t{anchor}'.rstrip())
    return rows


def check_inputs(root):
    expected = (Path(__file__).with_name('v13_k0_bindings.tsv')).read_text().splitlines()
    actual = marker_inventory(root)
    if actual != expected:
        import difflib
        diff = '\n'.join(difflib.unified_diff(expected, actual, n=1, lineterm=''))
        raise ValueError('missing, moved or duplicate source marker\n' + diff[:1024])
    inputs(root)


def strict_busy_envelope():
    source = cpp.function(cpp.read(ROOT / 'src/core/script_busy.inc'), 'script_busy_parse')
    source = source.replace('DispatchResult script_busy_parse(Client* c)',
                            'IoLoop::DispatchResult IoLoop::strict_script_busy_parse(Client* c)')
    return ("#if !TOMO_STRICT_BUILD && defined(TOMO_MDBQSBR_TEST)\n" +
            render(str(source), inputs(ROOT)) + "\n#endif")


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
    templates = inputs(ROOT)
    ex = cpp.read(ROOT / 'src/core/ex_loop.h')
    io = cpp.read(ROOT / 'src/core/io_loop.h')
    boot = cpp.read(ROOT / 'src/core/genthread.cc')
    start, end = cpp.class_span(io, 'ReadLocalDemotionPlan')
    demotion = cpp.Source(base.rename(io[start:end].rstrip(), {'ReadLocalDemotionPlan': 'r7_ReadLocalDemotionPlan'}))
    demotion = demotion.replace('class r7_ReadLocalDemotionPlan {', 'class IoLoop::r7_ReadLocalDemotionPlan {')
    demotion = render(str(demotion), templates)
    bodies, declarations = [demotion], {}
    learning_decls = [templates['learn_decl']]
    bodies.append(templates['learn_body'])
    method = 'long_yield_rotation'
    source = cpp.read(ROOT / 'src/core/ex_long_yield.inc')
    body = cpp.function(source, method)
    name = 'learn_' + method
    body = render(str(base.rename(body, {method: name})), templates)
    signature, rest = body.split('{', 1)
    learning_decls.append(signature.rstrip() + ';')
    signature = re.sub(r'\s*=\s*(?:false|true|nullptr)\b', '', signature)
    signature = cpp.Source(signature).replace(name + '(', 'ExLoop::' + name + '(')
    bodies.append(str(signature) + '{' + rest)

    for owner, source, methods in (('ExLoop', ex, base.EX), ('IoLoop', io, IO)):
        names = {name: 'r7_' + name for name in methods}
        if owner.startswith('Ex'):
            names.update(drain_tasks='r7_drain_tasks',
                         drain_tasks_read_local_interleaved='r7_drain_tasks_read_local_interleaved')
        else:
            names.update({name: 'r7_' + name for name in base.EX if name.startswith('fused_')})
            names['parse_entry'] = 'r7_parse_entry'
        decls = []
        for method in methods:
            body = cpp.Source(base.rename(function(source, method), names))
            body = cpp.Source(render(str(body), templates))
            opening = body.index('{') + 1
            head = templates.get(method, '')
            head += '\n    TOMO_R7_PATH();'
            body = body[:opening] + head + body[opening:]
            if method in ('parse_and_dispatch', 'fused_demote_local_read_batch'):
                body = cpp.Source(cpp.rename(body, {'ReadLocalDemotionPlan': 'r7_ReadLocalDemotionPlan'}))
            signature, rest = body.split('{', 1)
            decls.append(signature.rstrip() + ';')
            signature = re.sub(r'\s*=\s*(?:false|true|void|nullptr|0|kGenthreadExBatchOps)\b', '', signature)
            signature = cpp.Source(signature).replace('r7_' + method + '(', owner + '::r7_' + method + '(', 1)
            if method == 'parse_and_dispatch':
                signature = signature.replace('DispatchResult ', 'IoLoop::DispatchResult ')
            bodies.append(signature + '{' + rest)
        if owner.startswith('Ex'):
            decls.extend(learning_decls)
        declarations[owner] = '\n'.join(decls)
    bodies.append(base.rename(function(boot, 'IoLoop::run_fused', False),
                             {'run_fused': 'run_fused_reordered', 'run_loop': 'r7_run_loop'}))
    bodies.append('namespace {\n' + base.rename(function(boot, 'pin_fused_thread', False), {}) + '\n}')
    # The turn of a worker that waits inside a command (a snapshot, a library): a pass, then the paused
    # long commands. The armed one also runs the held service (stall11, AUD-D D-S1-1): reorder.cc's
    # authored prefix.
    bodies.append('static ' + base.rename(function(boot, 'run_fused_server', False),
                    {'run_fused_server': 'run_fused_server_reordered', 'run_fused': 'run_fused_reordered',
                     'fused_progress_pass': 'r7_fused_progress_pass'}))
    generated = '\n\n'.join(bodies) + '\n'
    names = {'r7_' + name for name in (*IO, *base.EX)}
    for name in sorted(names):
        spans = [token for token in cpp.lex(generated) if token.text == name]
        if not spans: raise ValueError('missing generated binding: ' + name)
        at = spans[0].start
        generated = generated[:at] + '/* TOMO_TOOL_BIND ' + name + ' */' + generated[at:]
    return generated, declarations


# Compatibility for the old in-memory deletion control. This site
# now lives in authored source. Regeneration never rewrites the prefix.
def held_reorderbarrier(source):
    prefix = (ROOT / 'src/core/reorder.cc').read_text().split(base.BEGIN)[0]
    start = 'template <bool IofusedPrivateQueue>\nvoid ExLoop::held_admit_special'
    end = 'template <bool IofusedPrivateQueue>\nvoid ExLoop::held_batch'
    if start in source:
        return source
    missing = prefix[prefix.index(start):prefix.index(end)]
    return str(cpp.Source(source.replace(end, missing + end, 1)).replace(
        'held_admit_all<IofusedPrivateQueue>(r7::BarrierAdmissions); ordinary(&task, 1);',
        'held_admit_special<IofusedPrivateQueue>(task);\n            ordinary(&task, 1);'))


def strict_envelope(bodies):
    # A second emission site instantiates only Strict=true. The definitions are
    # identical to the generated R7 parser/plan; extern templates keep that new
    # code out of the existing reorder.cc compiler budget.
    start, end = cpp.class_span(bodies, 'IoLoop::r7_ReadLocalDemotionPlan')
    strict = ('// GENERATED by tests/r7shadow_sync.py; do not edit.\n' +
              bodies[:end] + '\n\n' + str(cpp.function(cpp.Source(bodies), 'r7_parse_and_dispatch')) + '\n')
    strict = re.sub(r'/\* TOMO_TOOL_BIND [^*]+\*/', '', strict)
    needle = 'TOMO_ASSERT_SALT(scatter_dispatch.barrier || !(spec->flags & CmdFlags::Write), 1);'
    strict = str(cpp.Source(strict).replace(needle, needle.replace(', 1);', ', 2);')))
    strict += '\n' + strict_busy_envelope() + '\n'
    return strict


def update_strict(strict_path, strict, write):
    if not strict_path.exists() or strict_path.read_text() != strict:
        if not write: raise ValueError('stale strict R7 emission envelope')
        strict_path.write_text(strict)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--write', action='store_true')
    parser.add_argument('destination', nargs='?', choices=['-'], help='regenerate in place')
    args = parser.parse_args()
    check_inputs(ROOT)
    bodies, declarations = envelopes()
    path = ROOT / 'src/core/reorder.cc'
    base.update(path, bodies, args.write)
    for owner, filename in [('ExLoop', 'ex_loop.h'), ('IoLoop', 'io_loop.h')]:
        base.update(ROOT / 'src/core' / filename,
                    ''.join('    ' + line + '\n' for line in declarations[owner].splitlines()), args.write)
    strict_path = ROOT / 'src/core/strict_order_r7.inc'
    update_strict(strict_path, strict_envelope(bodies), args.write)
    removal_inventory(ROOT)
    print('R7 shadow production envelopes: current')
