"""Armed service must leave kernel entry to IO; restoration controls, no sockets."""
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import source_tokens as cpp
root = Path(__file__).resolve().parents[1]


def check(source):
    body = cpp.function(source, 'held_owner_service')
    tokens = cpp.tokens(body)
    assert not any('submit' in t for t in tokens if t != 'submitted')
    assert 'early_ns' not in tokens
    assert 'submitted(witness)' not in body
    assert '(void)prepared;' in body
    assert body.index('if (!pending())') < body.index('long_yield_freeze(') < body.index('const auto service = long_yield_service(')
    assert 'return held.size || (long_yield_pending_ && !long_yield_pending_->empty());' in body
    assert 'deep ? 0 : scale(now - held.service_end)' in body
    assert 'scale(long_yield_quantum_ns_)' in body


source = cpp.read(root / 'src/core/reorder.cc')
check(source)
for restored in (
    'submit_before_long(*prepared, diagnostics, [&] { return held_clock(); });',
    'prepared->submit_and_reap();',
    'submitted(witness);',
    'uint64_t early_ns = 1;',
):
    try:
        check(source.replace('(void)prepared;', restored))
    except (AssertionError, ValueError):
        continue
    raise SystemExit('FAIL armed early-entry restoration accepted: ' + restored)
print('PASS armed service: no kernel entry for held/continuation; unchanged S/Q; four restoration controls rejected')
