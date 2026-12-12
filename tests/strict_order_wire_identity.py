#!/usr/bin/env python3
"""COMMAND wire and INFO schema/stable-value identity for all disarmed configurations.
Dynamic INFO values are retained, not normalized away or claimed byte-identical.
"""
import argparse
import json
from pathlib import Path
import _lib
from read_local_hash import WireFile
from rlhash_lane import boot
from strict_order_lane import CONFIGS,config


def capture(binary,out,a,cfg,post):
    with boot(binary,a.port,a.cores,out,**cfg,extra=(['--strict-order','0'] if post else [])+['--databases','1']):
        c=_lib.Conn('127.0.0.1',a.port);c.file=WireFile(c.file)
        c.must('COMMAND');wire=bytes(c.file.bytes);(out/'command.resp').write_bytes(wire)
        info=c.must('INFO','all').decode();(out/'info.txt').write_text(info)
        rows=[line.split(':',1) for line in info.splitlines() if line and not line.startswith('#')]
        keys=[k for k,v in rows];values=dict(rows)
        assert not any(k.startswith('strict_order') for k in keys),'strict INFO leaked at zero'
        pairs=c.must('CONFIG','GET','*');config_values=dict(zip(pairs[::2],pairs[1::2]))
        # Pre-1.2 references lack this option; the strictv baseline has it.
        if b'strict-order' in config_values:
            assert config_values.pop(b'strict-order')==b'0'
        if post:
            error=c.cmd('CONFIG','SET','strict-order',1)
            assert isinstance(error,Exception) and 'immutable' in str(error).lower(),error
        (out/'config.json').write_text(json.dumps({k.decode():v.decode() for k,v in config_values.items()},indent=2))
        c.close();return wire,keys,values,config_values


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--pre',required=True);p.add_argument('--post',required=True);p.add_argument('--output',required=True)
    p.add_argument('--cores',default='0-7');p.add_argument('--port',type=int,default=26000)
    a=p.parse_args();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True);results=[]
    for name in CONFIGS:
        cfg=config(name);before=capture(a.pre,out/(name+'-pre'),a,cfg,False);after=capture(a.post,out/(name+'-post'),a,cfg,True)
        assert before[0]==after[0],('COMMAND changed',name)
        assert before[1]==after[1],('INFO schema/order changed',name,set(before[1])^set(after[1]))
        assert before[3]==after[3],('CONFIG changed beyond strict-order',name)
        stable=[k for k in before[1] if k.startswith(('read_local_','redis_version','tomokv_version'))]
        stable += [k for k in ('thread_mode','io_threads','ex_threads','fused_threads','shards','arch_bits',
                              'multiplexing_api','atomic','reorder','read_local','allocator') if k in before[2]]
        assert all(before[2][k]==after[2][k] for k in stable),('stable INFO value changed',name)
        differences={k:[before[2][k],after[2][k]] for k in before[1] if before[2][k]!=after[2][k]}
        row=dict(configuration=name,status='PASS',COMMAND_bytes=len(before[0]),INFO_fields=len(before[1]),
                 stable_fields=stable,runtime_value_differences=differences)
        results.append(row);print('PASS',name,'COMMAND wire; INFO schema and stable fields; CONFIG only adds strict-order',flush=True)
    (out/'identity.json').write_text(json.dumps(results,indent=2)+'\n')


if __name__=='__main__':main()
