#!/usr/bin/env python3
"""Offline relocation-adapter controls. Compile fixtures; never boot a server."""
import argparse
from pathlib import Path
import subprocess
import sys

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tools'))
from lbstall_artifacts import Elf
from strict_boot_link import HELPER,VALIDATE,wrap

FIXTURE='''namespace tomo_db0 {
struct Config { unsigned strict_order=0, atomic=1; };
__attribute__((noinline)) int validate_config(const Config& c) { return c.atomic>1; }
}
int other() { tomo_db0::Config c; return tomo_db0::validate_config(c); }
int main(int argc,char**) { tomo_db0::Config c;
%s
}
'''


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--cores',default='0-111');p.add_argument('--output',required=True)
    a=p.parse_args();out=Path(a.output).resolve();out.mkdir(parents=True,exist_ok=True)
    for name,body,valid in [('single','return tomo_db0::validate_config(c);',True),
                            ('negative-control-missing','return argc;',False),
                            ('negative-control-double','int first=tomo_db0::validate_config(c); c.atomic=argc; return first+tomo_db0::validate_config(c);',False)]:
        source=out/(name+'.cc');source.write_text(FIXTURE%body)
        original=source.with_suffix('.o');candidate=out/(name+'-wrapped.o')
        subprocess.run(['taskset','-c',a.cores,'g++','-O0','-c',str(source),'-o',str(original)],check=True)
        before=original.read_bytes()
        try:wrap(original,candidate)
        except AssertionError:
            assert not valid
            assert not candidate.exists()
        else:
            assert valid
            elf=Elf(candidate)
            calls=[]
            for section,rows in elf.relocs.items():
                for offset,kind,symbol,addend in rows:
                    if kind!=4 or symbol['name'] not in (HELPER,VALIDATE):continue
                    owners=[s['name'] for s in elf.symbols if s['info']&15==2 and s['sec']==section
                            and s['value']<=offset<s['value']+s['size']]
                    assert len(owners)==1
                    calls.append((owners[0],symbol['name']))
            assert sorted(calls)==sorted([('main',HELPER),('_Z5otherv',VALIDATE)]),calls
            helper=next(s for s in elf.symbols if s['name']==HELPER)
            assert helper['sec']==0 and helper['info']==0x12
            twice=out/'negative-control-already-wrapped.o'
            try:wrap(candidate,twice)
            except AssertionError:assert not twice.exists()
            else:raise AssertionError('already wrapped object accepted')
        assert original.read_bytes()==before,'input object mutated'
        print('PASS',name,flush=True)
    print('PASS negative-control-already-wrapped',flush=True)


if __name__=='__main__':main()
