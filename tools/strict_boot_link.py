#!/usr/bin/env python3
"""Wrap only main's existing validation call, leaving compiler code bytes intact.

The wrapped call reaches tomokv_engine_select (src/core/strict_boot.cc): the boot-time engine
selection of the one executable (--strict-order 1 runs the linked strict engine).

GNU ld --wrap applies to undefined references across a whole link. Here the
validator is a weak inline definition in main.o, and the multi-database main
must stay untouched. Redirect exactly one ELF64/x86-64 PLT32 call relocation
in the primary default main object instead. Fail closed on any compiler shape
change; never search or replace arbitrary instruction bytes.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile
from lbstall_artifacts import Elf

HELPER='tomokv_engine_select'
VALIDATE='_ZN8tomo_db015validate_configERKNS_6ConfigE'


def wrap(source,destination):
    if not __debug__:
        raise RuntimeError('strict boot relocation checks require Python without -O/PYTHONOPTIMIZE')
    original=Elf(source)
    assert original.kind==1 and struct.unpack_from('<H',original.data,18)[0]==62, 'expected x86-64 relocatable ELF'
    assert not any(s['name']==HELPER for s in original.symbols), 'input is already wrapped'
    destination.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='strict-boot-',dir=destination.parent) as temporary:
        added=Path(temporary)/'with-symbol.o'
        subprocess.run(['objcopy','--add-symbol',HELPER+'=0,global',str(source),str(added)],check=True)
        elf=Elf(added);data=bytearray(elf.data)
        symbol_tables=[(i,s) for i,s in enumerate(elf.sections) if s[1]==2]
        assert len(symbol_tables)==1,'expected one symbol table'
        table_index,table=symbol_tables[0]
        matches=[(i,s) for i,s in enumerate(elf.tables[table_index]) if s['name']==HELPER]
        assert len(matches)==1,'helper symbol missing/ambiguous'
        helper_index,helper=matches[0]
        assert helper['sec']==0xfff1 and helper['value']==0 and helper['size']==0
        # objcopy adds an absolute symbol. Turn it into an undefined global
        # function; the separate strict_boot.o supplies the sole definition.
        struct.pack_into('<BBHQQ',data,table[4]+helper_index*table[9]+4,0x12,0,0,0,0)
        owners=[s for s in elf.symbols if s['name'] in ('main','main.cold') and s['info']&15==2]
        assert any(s['name']=='main' for s in owners),'main function missing'
        sites=[]
        for reloc in elf.sections:
            if reloc[1]!=4 or reloc[6]!=table_index:continue
            for at in range(reloc[4],reloc[4]+reloc[5],reloc[9]):
                offset,info,addend=struct.unpack_from('<QQq',data,at)
                target=elf.tables[table_index][info>>32]
                if target['name']!=VALIDATE:continue
                owning=[s for s in owners if s['sec']==reloc[7] and s['value']<=offset<s['value']+s['size']]
                if not owning:continue
                assert len(owning)==1 and info&0xffffffff==4 and addend==-4,'unexpected validation relocation'
                code=elf.section_data(reloc[7])
                assert offset and code[offset-1]==0xe8,'validation relocation is not a direct CALL'
                struct.pack_into('<Q',data,at+8,(helper_index<<32)|4)
                sites.append(dict(function=owning[0]['name'],section=elf.names[reloc[7]],offset=offset,
                                  old_target=VALIDATE,new_target=HELPER))
        assert len(sites)==1, f'expected exactly one main validation call, found {sites}'
        added.write_bytes(data);wrapped=Elf(added)
        executable=lambda image:{image.names[i]:image.section_data(i) for i,s in enumerate(image.sections) if s[2]&4}
        assert executable(original)==executable(wrapped),'executable section bytes changed'
        added.replace(destination)
    receipt=dict(source=str(source),destination=str(destination),sites=sites,
                 executable_bytes_unchanged=True,source_sha256=hashlib.sha256(original.data).hexdigest(),
                 wrapped_sha256=hashlib.sha256(data).hexdigest())
    destination.with_suffix('.strict-boot.json').write_text(json.dumps(receipt,indent=2)+'\n')
    print('strict boot: wrapped exactly one main validation relocation; compiler code bytes unchanged')


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source',type=Path);parser.add_argument('destination',type=Path)
    args=parser.parse_args();wrap(args.source.resolve(),args.destination.resolve())
