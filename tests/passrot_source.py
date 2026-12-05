#!/usr/bin/env python3
"""Keep the separately compiled capped body in sync with the inline traversal."""
from pathlib import Path
import sys
import textwrap

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import source_tokens as cpp


def check(source):
    ordinary = str(cpp.function(source, 'flush_ready'))
    rotating = str(cpp.function(source, 'visit_active_rotating'))
    assert '__attribute__((noinline))' in rotating
    assert 'always_inline' not in rotating and 'cold' not in rotating
    assert 'if (kEp || !pass_requests_local || !pass_requests_local->rotating)' in ordinary
    start = ordinary.index('            for (size_t idx')
    ordinary = textwrap.dedent(ordinary[start:ordinary.index('\n        } else {', start)])
    rotating = textwrap.dedent(rotating[rotating.index('        for (size_t idx'):
                                        rotating.rindex('\n        return work;')])
    rotating = rotating.replace(
        'for (size_t idx = scan.start(); scan.valid(idx, active_.size());)',
        'for (size_t idx = 0; idx < active_.size();)')
    rotating = rotating.replace('    const uint64_t charged_before = scan.before(active_.size());\n', '')
    rotating = rotating.replace('''    const bool still_here = idx < active_.size() && active_.at(idx) == c;
    scan.charged(idx, charged_before, still_here);
    if (!still_here) {
        scan.erased(idx, active_.size());
        continue;
    }''', '    if (idx >= active_.size() || active_.at(idx) != c) continue;')
    rotating = '\n'.join(line for line in rotating.splitlines() if 'scan.erased(' not in line)
    assert cpp.tokens(ordinary) == cpp.tokens(rotating), 'active visit bodies drifted'


if __name__ == '__main__':
    source = cpp.read(Path(__file__).resolve().parents[1] / 'src/core/io_loop.h')
    check(source)
    # Both the separation and the shared behaviour must have rejecting controls.
    for old, new in [('__attribute__((noinline)) uint32_t visit_active_rotating',
                      '__attribute__((always_inline)) uint32_t visit_active_rotating'),
                     ('scan.charged(idx, charged_before, still_here);',
                      'scan.charged(idx, charged_before, still_here); work++;')]:
        assert old in source
        try:
            check(cpp.Source(source.replace(old, new, 1)))
        except AssertionError:
            pass
        else:
            raise AssertionError('passrot source negative control passed')
    print('PASS passrot source: isolated capped body, identical per-client work, negative controls')
