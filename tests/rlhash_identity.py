#!/usr/bin/env python3
"""Compare disarmed COMMAND wire bytes and INFO schema/stable fields with PRE.
CONFIG GET * must also match. Process IDs, timestamps, memory gauges and asynchronous counters necessarily vary
between two identical boots; all value differences are retained for review.
"""
import argparse
import json
from pathlib import Path
import _lib
from read_local_hash import WireFile
from rlhash_lane import boot


def capture(binary, port, cores, output, engine, mode, databases):
    with boot(binary, port, cores, output, engine=engine, mode=mode, read_local=0,
              atomic=1, reorder=0, extra=("--databases", str(databases))):
        c = _lib.Conn('127.0.0.1', port)
        c.file = WireFile(c.file)
        registry = c.must('COMMAND')
        wire = bytes(c.file.bytes)
        (output / 'command.resp').write_bytes(wire)
        info = c.must('INFO', 'all').decode()
        (output / 'info.txt').write_text(info)
        rows = [line.split(':',1) for line in info.splitlines() if line and not line.startswith('#')]
        keys = [k for k,v in rows]; values = dict(rows)
        assert not any(k.startswith('read_local_hash_') for k in keys), 'disarmed INFO leaked hash fields'
        c.file.bytes.clear()
        config = c.must('CONFIG', 'GET', '*')
        (output / 'config.resp').write_bytes(bytes(c.file.bytes))
        debug = c.must("DEBUG", "RL-DRAIN")
        (output / "rl-drain.resp").write_bytes(debug)
        assert b" key_admits " not in debug, "disarmed DEBUG leaked ordering counters"
        c.close()
        return wire, keys, values, config, debug


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--pre',required=True);p.add_argument('--post',required=True)
    p.add_argument('--output',required=True);p.add_argument('--port',type=int,default=21200)
    p.add_argument('--cores',default='0-7');a=p.parse_args()
    out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    all_results=[]
    for engine in ('epoll','uring'):
        for mode,databases in (("1s", 1), ("1s", 16), ("2s", 1), ("2s", 16)):
            tag=f'{engine}-{mode}-rl0-db{databases}'
            before=capture(a.pre,a.port,a.cores,out/(tag+'-pre'),engine,mode,databases)
            after=capture(a.post,a.port,a.cores,out/(tag+'-post'),engine,mode,databases)
            assert before[3]==after[3], ('CONFIG GET * changed', tag,
                [(before[3][i], before[3][i+1], after[3][i+1]) for i in range(0, min(len(before[3]), len(after[3])), 2)
                 if before[3][i:i+2] != after[3][i:i+2]])
            assert before[0]==after[0],('COMMAND wire changed',tag)
            assert before[4]==after[4],('DEBUG RL-DRAIN changed',tag)
            assert before[1]==after[1],('INFO field order/schema changed',tag,set(before[1])^set(after[1]))
            stable=[k for k in before[1] if k.startswith(('read_local_','redis_version','tomokv_version'))]
            stable += [k for k in ('thread_mode','io_threads','ex_threads','fused_threads','shards','arch_bits',
                                   'multiplexing_api','atomic','reorder','read_local','allocator') if k in before[2]]
            for k in stable: assert before[2][k]==after[2][k],(tag,k,before[2][k],after[2][k])
            differences={k:[before[2][k],after[2][k]] for k in before[1] if before[2][k]!=after[2][k]}
            result=dict(cell=tag,COMMAND_bytes=len(before[0]),CONFIG_entries=len(before[3])//2,INFO_fields=len(before[1]),DEBUG_RL_DRAIN_bytes=len(before[4]),
                        stable_fields=stable,build_metadata={k:differences[k] for k in differences if k.startswith("redis_git_")},
                        runtime_value_differences=differences)
            all_results.append(result)
            print('PASS',tag,'COMMAND byte identity; CONFIG identity; INFO schema/order and',len(stable),'stable fields',flush=True)
    (out/'identity.json').write_text(json.dumps(all_results,indent=2)+'\n')


if __name__=='__main__':main()
