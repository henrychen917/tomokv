#!/usr/bin/env python3
"""Build-only source mutants and bounded serverless assertions; never start a server."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
MUTANTS = {
    'scope': ('src/core/ex_loop.h', 'client_work.emplace(*loop->srv_, loop->self_->id());',
              '(void)loop;', 'scope', 'cmdtax R7 timed batch owns client scope'),
    'retire': ('src/net/wb.h', 'if (TrackOutput || (limit_refresh && output_limit_armed(c)))',
               'if (TrackOutput)', 'retire', 'cmdtax retirement limit refresh closes before send'),
    'stale': ('src/net/wb.h', 'const uint8_t armed = limit_armed_->load',
              'static const uint8_t armed = limit_armed_->load', 'limits',
              'cmdtax live normal limit refreshed and closes'),
    'counter': ('src/cmd/slowlog.cc', 'total += slot.value.load(std::memory_order_relaxed);',
                'if (&slot != &g_batches_timed[1]) total += slot.value.load(std::memory_order_relaxed);',
                'counter', 'cmdtax all worker counts summed'),
    'singleton': ('src/core/ex_loop.h', 'if (loop->slowlog_state_.escalate_batches || n == 1)',
                  'if (loop->slowlog_state_.escalate_batches)', 'slowlog', 'cmdtax slow singleton recorded'),
    'escalate': ('src/core/ex_loop.h', 'loop->slowlog_state_.escalate_batches = kSlowlogEscalateBatches;',
                 'loop->slowlog_state_.escalate_batches = 0;', 'slowlog',
                 'cmdtax slow multi batch escalates without retrospective entries'),
    'local': ('src/core/io_loop.h', 'if (read_local_enabled) {\n                    read_local_demotion.emplace();',
              'if (true) {\n                    read_local_demotion.emplace();', 'local',
              'cmdtax local off constructs no plan'),
}

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('action', choices=['emit', 'check'])
p.add_argument('name', nargs='?', choices=MUTANTS)
a = p.parse_args()
if a.action == 'emit':
    target = ROOT / 'build/cmdtax-controls' / a.name / 'source'
    shutil.copytree(ROOT / 'src', target / 'src', dirs_exist_ok=True)
    file, old, new, _, _ = MUTANTS[a.name]
    path = target / file
    text = path.read_text()
    assert text.count(old) == 1, (a.name, text.count(old))
    path.write_text(text.replace(old, new))
else:
    for name, (_, _, _, row, assertion) in MUTANTS.items():
        result = subprocess.run([str(ROOT / 'build/cmdtax-controls' / name / 'unit'), row],
                                capture_output=True, text=True)
        assert result.returncode == 1 and assertion in result.stderr, (name, result)
        print('PASS cmdtax negative control', name, flush=True)

    # The command-name mechanism is a compiler contract plus linked-code evidence.
    # Its negative control deletes that contract in memory; no compiler flags change.
    def name_contract(source):
        assert '__attribute__((always_inline)) Slice cmd_name() const' in source, 'cmdtax inline name contract'
    source = (ROOT / 'src/exec/op.h').read_text()
    name_contract(source)
    try:
        name_contract(source.replace('__attribute__((always_inline)) Slice cmd_name() const',
                                     'Slice cmd_name() const'))
    except AssertionError as failure:
        assert str(failure) == 'cmdtax inline name contract'
    else:
        raise AssertionError('command-name negative control survived')
    for name in ('cmdtax-unit', 'cmdtax-db0-unit'):
        code = subprocess.check_output(['objdump', '-dC', str(ROOT / 'build' / name)], text=True)
        assert not re.search(r'\b(?:callq?|jmpq?)\s.*::Op::cmd_name\(\)', code), name
    print('PASS cmdtax command-name contract, deletion control and both linked images', flush=True)
