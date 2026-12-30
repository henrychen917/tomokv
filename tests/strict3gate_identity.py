#!/usr/bin/env python3
"""I-2 default layout and I-4 symbol placement, against the frozen I-1 source.

strict6single: the one executable also holds the strict engine, so I-4 requires every strict
IOP/order symbol to be in the strict namespaces (tomo_strict, tomo_strict_db0) and in the strict
sections (.tomokv_strict.*), none in the default namespaces or sections, and (positive control)
that the strict namespaces do contain them.
"""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys
ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tools'))
from lbstall_artifacts import Elf
from splitout_layout import SERVER_SIZES

FIELDS=['Op','Client','ThreadCtx','Shard','FlatStore','Rob<64>','AtomicEntry','Config','ExLoop','FusedExLoop','Server']


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    p.add_argument('--reference',type=Path,default=ROOT/'build/strictv1/pre/source')
    p.add_argument('--cores',default='0-111');a=p.parse_args();out=a.output.resolve();out.mkdir(parents=True,exist_ok=True)
    source=out/'layout.cc'
    source.write_text('#include "src/core/ex_loop.h"\nusing namespace tomo;\nextern "C" const uint64_t i2_layout[]={'+','.join('sizeof('+f+')' for f in FIELDS)+'};\n')
    rows=[]
    for db0 in (False,True):
        sizes=[]
        for name,tree in [('PRE',a.reference.resolve()),('POST',ROOT)]:
            obj=out/(name+('-db0' if db0 else '')+'.o')
            command=['taskset','-c',a.cores,'g++','-std=c++20','-O2','-I'+str(tree),
                     *(['-DTOMO_SINGLE_DATABASE=1','-Dtomo=tomo_db0'] if db0 else []),'-c',str(source),'-o',str(obj)]
            with obj.with_suffix('.log').open('w') as log:subprocess.run(command,stdout=log,stderr=subprocess.STDOUT,check=True)
            elf=Elf(obj);symbol=next(s for s in elf.symbols if s['name']=='i2_layout')
            section=elf.sections[symbol['sec']];start=section[4]+symbol['value']-section[3]
            sizes.append(list(struct.unpack('<'+str(len(FIELDS))+'Q',elf.data[start:start+symbol['size']])))
        # The pressure flags are the only new bytes. splitout_layout.py
        # also checks their member name, offset and extent in linked DWARF.
        index=FIELDS.index('Server')
        assert tuple(image[index] for image in sizes)==SERVER_SIZES['tomo_db0' if db0 else 'tomo'],(db0,sizes)
        expected=sizes[0].copy()
        expected[index]+=256
        assert expected==sizes[1],(db0,sizes)
        rows.append(dict(namespace='db0' if db0 else 'generic',status='PASS',sizes=dict(zip(FIELDS,sizes[1]))))
    (out/'i2-layouts.json').write_text(json.dumps(rows,indent=2)+'\n')
    symbols=subprocess.check_output(['nm','-C','--defined-only',str(a.binary.resolve())],text=True)
    elf=Elf(a.binary.resolve())
    strict_ranges=[(s[3],s[3]+s[5]) for name,s in zip(elf.names,elf.sections) if name.startswith('.tomokv_strict.') and s[5]]
    # Thread-locals carry TLS-segment offsets: the strict engine's form the segment's first pages.
    tls_prefix=next((s[5] for name,s in zip(elf.names,elf.sections) if name=='.tomokv_strict.tdata'),0)
    tls_values={sym['value'] for sym in elf.symbols if sym['info']&15==6}
    names=['order::Iop','order::MWaiters','order::Prefix','order::publish_nb','order::rollback_nb',
           'strict_m_debug_frame','strict_gate_or_park','strict_gate_slow','strict_park','strict_release_bucket',
           'strict_reap_index','strict_service_held','strict_reap_held',
           'strict_gate_ready','strict_older_writes_performed','blocking_strict_m_defer',
           'strict_collect_', 'strict_claim_instant', 'strict_read_dispatch_entry', 'strict_blocking_read_dispatch',
           'strict_expiry_', 'strict_cleanup_now_ms', 'order::ReadCollect', 'order::read_collect',
           # STRICT4MK additions
           'strict_mark', 'KeyMarks', 'StrictMemberMark', 'strict_reader_classes', 'strict_pending_',
           'strict_multi_command_writes', 'strict_read_decides_without_ticket',
           'strict_multi_read_join_ready', 'LookupReadScope', 'lookup_read_depth', 'resolved_ticket',
           # STRICT5POLL additions (the polling gate)
           'strict_prepare_sleep', 'strict_poll_batched', 'strict_poll_snapshot', 'strict_take_runnable',
           'strict_chain_', 'strict_entry_waits', 'strict_entry_owes_gate', 'strict_bind_sleeper',
           'strict_unregister_', 'wake_sleepers', 'strict_progress', 'bind_sleeper', 'ring_sleeper']
    strict_ns=('tomo_strict::','tomo_strict_db0::')
    matched=[line for line in symbols.splitlines() if any(name in line for name in names)]
    in_strict=lambda line:any(ns in line for ns in strict_ns)
    def placed(line):
        value=int(line.split()[0],16)
        if value in tls_values and value<tls_prefix: return True
        return any(lo<=value<hi for lo,hi in strict_ranges)
    unexpected=[line for line in matched if not in_strict(line)]
    misplaced=[line for line in matched if in_strict(line) and line.split()[1] not in 'Uw' and not placed(line)]
    assert not unexpected,unexpected[:20]
    assert not misplaced,misplaced[:20]
    found={name:sum(name in line for line in matched) for name in names}
    # Positive control: the check sees the polling gate and order plumbing of the strict engine.
    for name in ('strict_poll_batched','strict_gate_or_park','order::Prefix','strict_bind_sleeper'):
        assert found[name],name
    (out/'i4-symbols.json').write_text(json.dumps(dict(status='PASS',binary=str(a.binary.resolve()),checked=names,
        unexpected=[],misplaced=[],strict_namespace_symbols=len(matched),per_name=found),indent=2)+'\n')
    print(f'PASS I-2 generic/db0 default layouts; I-4 no IOP symbols in the default namespaces or sections '
          f'({len(matched)} in the strict engine)')


if __name__=='__main__':main()
