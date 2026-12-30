"""Check the parser entry sites in both expansions and reject a stale R7 copy."""
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import source_tokens as cpp
import r7shadow_sync as sync


def check(bodies):
    for name in ('on_recv', 'on_recv_multishot', 'drive_tls'):
        assert 'parse_entry' not in bodies[name]
        assert 'mark_active' in bodies[name]
    loop = bodies['run_loop']
    assert loop.index('for_each_cqe') < loop.index('capacity_wait_retry') < loop.index('flush_ready<')
    ready = bodies['flush_ready']
    assert ready.count('visit_active_rotating') == 1 and 'parse_entry' not in ready
    walk = bodies['visit_active_rotating']
    assert walk.index('offer_fresh') < walk.index('parse_entry')
    # Who is refused goes into the line, and the round begins there (docs/design/worker-scheduling.md).
    assert walk.index('round.step(') < walk.index('parse_entry') < walk.index('turns_.join(c)')
    parse = bodies['parse_and_dispatch']
    assert 'batch_start_ops' not in parse and 'PassRequestCharge' not in parse
    assert parse.index('PassVisit') < parse.index('limit_wait_visit') < parse.index('visit.end')
    assert parse.index('++visit.pass->used') < parse.index('ParseResult::Error) [[')


def main():
    core = ROOT / 'src/core'
    for filename, prefix in [('io_loop.h', ''), ('reorder.cc', 'r7_')]:
        source = cpp.read(core / filename)
        bodies = {name: str(cpp.function(source, prefix + name))
                  for name in ('on_recv', 'on_recv_multishot', 'drive_tls', 'run_loop',
                               'flush_ready', 'visit_active_rotating', 'parse_and_dispatch')}
        check(bodies)
        for name, old, new in [('drive_tls', 'mark_active(c)', 'parse_entry<true>(c)'),
                               ('visit_active_rotating', 'offer_fresh', 'always_run'),
                               ('parse_and_dispatch', 'limit_wait_visit', 'omit_wait_gate')]:
            mutant = dict(bodies)
            assert old in mutant[name]
            mutant[name] = mutant[name].replace(old, new)
            try:
                check(mutant)
            except (AssertionError, ValueError):
                continue
            raise AssertionError('undetected mutation in ' + name)
        print('PASS', filename, 'and three rejecting controls')
    bodies, _ = sync.envelopes()
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as root:
        for name, expected, update in [('reorder.cc', bodies, sync.base.update),
                                       ('strict_order_r7.inc', sync.strict_envelope(bodies), sync.update_strict)]:
            target = Path(root) / name
            original = (core / name).read_text()
            target.write_text(original.replace('limit_wait_visit(c, visit);', ''))
            assert target.read_text() != original
            try:
                update(target, expected, False)
            except (AssertionError, ValueError):
                pass
            else:
                raise AssertionError('accepted stale ' + name)
            update(target, expected, True)
            assert target.read_text() == original
            print('PASS', name, 'stale gate rejected and regenerated')


if __name__ == '__main__':
    main()
