#!/usr/bin/env python3
"""Shared envelope helpers and compatibility entry for tests/r7shadow_sync.py.

There is one generator for the surviving fused shadow call graph. This check
never builds or runs an executable.
"""
from pathlib import Path
import re
import source_tokens as cpp

ROOT = Path(__file__).resolve().parents[1]
EX = ('fused_baseline_pass', 'fused_pass_impl', 'fused_baseline_sweep',
      'fused_sweep_impl', 'sweep')
BEGIN = '// BEGIN R7 GENERATED ENVELOPES\n'
END = '// END R7 GENERATED ENVELOPES\n'


def function(source, name, member=True):
    if str(source).count('TOMO_TOOL_FUNCTION ' + name + ' ') != 1:
        raise ValueError('missing or duplicate source function marker ' + name)
    return cpp.function(cpp.Source(source), name).strip()


def rename(text, names):
    aliases = {new: old for old, new in cpp.bindings(str(text)).items()}
    aliases.update(getattr(text, 'aliases', {}))
    text = cpp.rename(text, aliases)
    # Remove only real marker comments. A marker ending a line must not leave
    # trailing spaces when formatted input places it on a line of its own.
    for match in reversed(list(cpp.LEXER.finditer(text))):
        if match.lastgroup != 'comment' or not re.fullmatch(
                r'/\*\s*TOMO_TOOL_(?:BIND|FUNCTION)\s+[^*]+\*/', match[0]):
            continue
        start, end = match.span()
        newline = text.find('\n', end)
        if newline >= 0 and not text[end:newline].strip():
            end = newline
            while start and text[start - 1] in ' \t':
                start -= 1
        text = text[:start] + text[end:]
    text = cpp.rename(text, names)
    # The original generator also renamed function references in comments.
    # Preserve that documented shadow-call spelling, without editing literals.
    for match in reversed(list(cpp.LEXER.finditer(text))):
        if match.lastgroup != 'comment':
            continue
        comment = match[0]
        for before, after in names.items():
            comment = re.sub(r'\b' + re.escape(before) + r'(?=\s*[<(])', after, comment)
        text = text[:match.start()] + comment + text[match.end():]
    return text


def update(path, generated, write):
    root = next((q for q in path.resolve().parents if (q / 'src').is_dir()), None)
    old = cpp.Source(path.read_text(), cpp.source_aliases(root) if root else None)
    if old.count(BEGIN.strip()) != 1 or old.count(END.strip()) != 1:
        raise ValueError(f'missing or duplicate generated envelope marker in {path}')
    prefix, _, tail = old.partition(BEGIN.strip())
    current, end_marker, suffix = tail.partition(END.strip())
    if (not end_marker or not current.startswith('\n') or not current.endswith('\n')
            or not prefix.endswith('// clang-format off\n')
            or not re.match(r'\n *// clang-format on\n', suffix)):
        raise ValueError(f'moved generated envelope marker in {path}')
    generated = cpp.rename(generated, {stable: actual for actual, stable in old.aliases.items()})
    if write:
        updated = prefix + BEGIN + generated + END.rstrip() + suffix
        if updated != old:
            path.write_text(updated)
    elif current != "\n" + generated:
        raise ValueError(f'stale R7 envelope: {path}; run tools/reorder_sync.py --write')

if __name__ == '__main__':
    # One generator owns the surviving shadow envelopes; retain this old command
    # as an alias, so it cannot resurrect the retired split scheduler copies.
    import runpy
    runpy.run_path(str(ROOT / 'tests/r7shadow_sync.py'), run_name='__main__')
