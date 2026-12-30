"""Index linked code by symbol, including aliases and cold clones. No execution."""
import collections
import gzip
import hashlib
import mmap
from pathlib import Path
import re
import subprocess
import sys


def inventory(path):
    sections = {}
    readelf = subprocess.check_output(['readelf','-SW',path], text=True)
    for line in readelf.splitlines():
        match = re.match(r'\s*\[\s*(\d+)\]\s+(\S+)\s+PROGBITS\s+(\w+)\s+(\w+)\s+(\w+)\s+\w+\s+\w*X',line)
        if match:
            section, name, base, offset, size = match.groups()
            sections[section] = name, int(base,16), int(offset,16), int(size,16)
    symbols = {}
    ordinal = collections.Counter()
    with open(path,'rb') as stream, mmap.mmap(stream.fileno(),0,access=mmap.ACCESS_READ) as image:
        print(path,hashlib.sha256(image).hexdigest())
        for name,base,offset,size in sections.values():
            if name.endswith('.text'):
                print(name,hex(base),size)
        output = subprocess.check_output(['readelf','-sW',path], text=True)
        for line in output.split("Symbol table '.symtab'")[-1].splitlines():
            row = line.split()
            if len(row) < 8 or row[3] != 'FUNC' or row[6] not in sections:
                continue
            section,base,offset,length = sections[row[6]]
            address,size = int(row[1],16),int(row[2],0)
            assert base <= address <= base+length and address+size <= base+length
            start = address-base+offset
            name = row[7]
            key = section,name,ordinal[section,name]
            ordinal[section,name] += 1
            symbols[key] = (hex(address),size,hashlib.sha256(image[start:start+size]).hexdigest())
    return symbols


def compare(before,after,out):
    counts = collections.Counter()
    with gzip.open(out,'wt') as report:
        print('section','symbol','index','status','pre_pc','pre_bytes','pre_sha256',
              'post_pc','post_bytes','post_sha256',sep='\t',file=report)
        for key in sorted(before.keys() | after.keys()):
            absent = ('-',0,'-')
            old,new = before.get(key,absent),after.get(key,absent)
            status = ('added' if key not in before else 'missing' if key not in after else
                      'resized' if old[1]!=new[1] else 'changed' if old[2]!=new[2] else
                      'moved' if old[0]!=new[0] else 'identical')
            counts[key[0],status] += 1
            print(*key,status,*old,*new,sep='\t',file=report)
    for key,count in sorted(counts.items()):
        print(*key,count)


if __name__ == '__main__':
    compare(inventory(Path(sys.argv[1])),inventory(Path(sys.argv[2])),Path(sys.argv[3]))
