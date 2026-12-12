#!/usr/bin/env python3
"""Full linked nm/objdump receipt; normalize verified addresses, never operands.

The extra disabled template argument is a symbol-name change, not permission to
change parser instructions. Every function and clone is inventoried, in both
runtime namespaces. This tool never starts a server.
"""
import argparse
import bisect
from collections import defaultdict
import difflib
import json
from pathlib import Path
import re
import subprocess
import sys
import reorder_noop as audit
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from lbstall_artifacts import Elf


class StrictLiteralPools(audit.LiteralPools):
    """Check complete compiler value-table bytes, independent of GCC ordinals."""
    def __init__(self,path,nm):
        super().__init__(path,nm)
        self.tables={}
        for line in nm.splitlines():
            parts=line.split(None,3)
            if len(parts)==4 and parts[2]=='r' and re.fullmatch(r'CSWTCH\.\d+',parts[3]):
                at,size=int(parts[0],16),int(parts[1],16)
                for start,data in self.sections:
                    if start<=at and at+size<=start+len(data):
                        self.tables[at]=data[at-start:at-start+size].hex()

    def label(self,asm):
        normal=super().label(asm)
        if normal: return normal
        match=re.fullmatch(r'lea\s+-?0x[0-9a-f]+\(%rip\),%r[a-z0-9]+\s+#\s+([0-9a-f]+) <[^<>]+>',asm)
        if not match:return None
        at=int(match[1],16)
        if at in self.tables:return 'compiler-value-table-'+self.tables[at]
        # CONFIG help and INFO format strings exceed the historical 4096-byte
        # literal bound. Validate the entire printable, NUL-terminated string.
        for start,data in self.sections:
            offset=at-start
            if not 0<=offset<len(data):continue
            end=data.find(b'\0',offset)
            if end<=offset:continue
            value=data[offset:end+1]
            if any(c not in (9,10,13) and not 32<=c<=126 for c in value[:-1]):continue
            if any(a<at+len(value) and at<b for a,b in self.named):continue
            return 'literal-string-'+value.hex()
        return None

    def jump_label(self,index,body,instructions,addr,size):
        normal=super().jump_label(index,body,instructions,addr,size)
        if normal:return normal
        # Lua's formatter compares against the end of its FLAGS literal. An
        # arbitrary zero byte is not a string: prove the same function also
        # loads this exact literal's start and preserve every byte plus offset.
        endref=re.fullmatch(r'lea\s+-?0x[0-9a-f]+\(%rip\),%r[a-z0-9]+\s+#\s+([0-9a-f]+) <[^<>]+>',instructions[body[index]][1])
        if endref:
            target=int(endref[1],16)
            for start,data in self.sections:
                offset=target-start
                if not 0<offset<len(data) or data[offset]!=0:continue
                begin=data.rfind(b'\0',0,offset)+1
                value=data[begin:offset+1]
                if len(value)<2 or any(c not in (9,10,13) and not 32<=c<=126 for c in value[:-1]):continue
                base=start+begin
                if any(a<target+1 and base<b for a,b in self.named):continue
                if any(re.search(r'lea\s+.*#\s+'+format(base,'x')+r' <',instructions[at][1]) for at in body):
                    return 'literal-end-'+value.hex()
        # A 32-bit self move zero-extends before GCC's signed jump-table load.
        if index+1<len(body) and re.fullmatch(r'mov\s+%(e[a-z]+|r\d+d),%\1',instructions[body[index+1]][1]):
            reduced=body[:index+1]+body[index+2:]
            normal=super().jump_label(index,reduced,instructions,addr,size)
            if normal:return normal
        # A bounded byte load is the same index proof as cmp/ja on its
        # zero-extended register. Retain the exact memory operand, bound,
        # dispatch instructions and every destination in the table.
        if index>=3:
            bound=re.fullmatch(r'cmpb\s+\$0x([0-9a-f]+),(\(%r[a-z0-9]+\))',instructions[body[index-3]][1])
            loaded=re.fullmatch(r'movzbl\s+(\(%r[a-z0-9]+\)),%(e[a-z]+|r\d+d)',instructions[body[index-1]][1])
            if bound and loaded and bound[2]==loaded[1] and instructions[body[index-2]][1].startswith('ja '):
                modeled=dict(instructions)
                modeled[body[index-3]]=(instructions[body[index-3]][0],f'cmp $0x{bound[1]},%{loaded[2]}')
                reduced=body[:index-1]+body[index:]
                normal=super().jump_label(index-1,reduced,modeled,addr,size)
                if normal:return normal
        # GCC may bound a byte in memory, then load its zero-extended index
        # before the table LEA. Prove the matching address and the one harmless
        # register copy; the inherited checker still validates every table slot.
        if index>=4:
            bound=re.fullmatch(r'cmpb\s+\$0x([0-9a-f]+),(\(%r[a-z0-9]+\))',instructions[body[index-4]][1])
            loaded=re.fullmatch(r'movzbl\s+(\(%r[a-z0-9]+\)),%(e[a-z]+|r\d+d)',instructions[body[index-2]][1])
            copied=re.fullmatch(r'mov\s+%[a-z0-9]+,%([a-z0-9]+)',instructions[body[index-1]][1])
            if (bound and loaded and copied and bound[2]==loaded[1] and
                    instructions[body[index-3]][1].startswith('ja ') and
                    copied[1] not in (loaded[2], loaded[2].replace('e','r',1), loaded[1][2:-1])):
                modeled=dict(instructions)
                modeled[body[index-4]]=(instructions[body[index-4]][0],f'cmp $0x{bound[1]},%{loaded[2]}')
                reduced=body[:index-2]+body[index:]
                normal=super().jump_label(index-2,reduced,modeled,addr,size)
                if normal:return normal
        # A zero-length Slice passed directly to reply_bulk names an empty
        # literal. Require the actual NUL, zero length, and unchanged argument
        # registers; arbitrary zero bytes and switch tables are never folded.
        lea=re.fullmatch(r'lea\s+-?0x[0-9a-f]+\(%rip\),%rsi\s+#\s+([0-9a-f]+) <[^<>]+>',instructions[body[index]][1])
        if lea and index and re.fullmatch(r'xor\s+%edx,%edx',instructions[body[index-1]][1]):
            at=int(lea[1],16)
            if any(a<=at<b for a,b in self.named):return None
            nul=any(start<=at<start+len(data) and data[at-start]==0 for start,data in self.sections)
            if nul:
                for j in range(index+1,min(index+4,len(body))):
                    asm=instructions[body[j]][1]
                    if re.fullmatch(r'call\s+[0-9a-f]+ <[^<>]*reply_bulk[^<>]*>',asm):return 'empty-Slice-literal'
                    if not re.fullmatch(r'mov\s+%[a-z0-9]+,%rdi',asm):break
        return None



def normalization_controls():
    """Reject length, target, data and switch-slot mutations before auditing."""
    pools=StrictLiteralPools.__new__(StrictLiteralPools)
    pools.named=[];pools.tables={};pools.sections=[(100,b'\0')]
    instructions={0:([], 'xor %edx,%edx'), 2:([], 'lea 0x5b(%rip),%rsi # 64 <pool>'),
                  9:([], 'call 40 <reply_bulk>')}
    body=list(instructions)
    check=lambda:pools.jump_label(1,body,instructions,0,64)
    assert check()=='empty-Slice-literal'
    instructions[0]=([], 'mov $0x1,%edx');assert check() is None
    instructions[0]=([], 'xor %edx,%edx')
    instructions[9]=([], 'call 40 <unknown>');assert check() is None
    instructions[9]=([], 'call 40 <reply_bulk>')
    pools.sections=[(100,b'x')];assert check() is None
    pools.sections=[(100,b'\0')];pools.named=[(100,101)];assert check() is None
    pools.named=[]
    slots=lambda a,b:b''.join((v-512).to_bytes(4,'little',signed=True) for v in (a,b))
    pools.sections=[(512,slots(28,30))]
    instructions={0:([], 'cmpb $0x1,(%rdi)'),3:([], 'ja 3f <f+0x3f>'),
                  5:([], 'movzbl (%rdi),%eax'),8:([], 'mov %rdx,%rbp'),
                  11:([], 'lea 0x1ee(%rip),%rdx # 200 <table>'),
                  18:([], 'movslq (%rdx,%rax,4),%rax'),22:([], 'add %rdx,%rax'),
                  25:([], 'notrack jmp *%rax'),28:([], 'ret'),30:([], 'ret')}
    body=list(instructions);check=lambda:pools.jump_label(4,body,instructions,0,64)
    first=check();assert first=='local-switch-0x1c,0x1e'
    pools.sections=[(512,slots(30,28))];assert check()!=first
    pools.sections=[(512,slots(28,4096))];assert check() is None
    pools.sections=[(512,slots(28,30))]
    instructions[5]=([], 'movzbl (%rsi),%eax');assert check() is None
    instructions[5]=([], 'movzbl (%rdi),%eax')
    del instructions[8]
    body=list(instructions);check=lambda:pools.jump_label(3,body,instructions,0,64)
    assert check()==first
    pools.sections=[(512,slots(30,28))];assert check()!=first
    pools.sections=[(512,slots(28,4096))];assert check() is None
    pools.sections=[(512,slots(28,30))]
    instructions[5]=([], 'movzbl (%rsi),%eax');assert check() is None


def normalize_fence_islands(binary):
    """The existing .rlfence macro emits anonymous 28-byte code islands.

    Verify every instruction byte and the return function/offset. Objdump's
    nearest unrelated text symbol is not the identity of an orphan section.
    """
    elf=Elf(binary.path)
    section=elf.sections[elf.names.index('.rlfence')]
    data=elf.section_data(elf.names.index('.rlfence'));assert len(data)%28==0
    labels={};records=[]
    functions=[(name,f) for name,rows in binary.groups.items() for f in rows]
    for offset in range(0,len(data),28):
        block=data[offset:offset+28];at=section[3]+offset
        assert block[:23].hex() in ('488b7268480fa3f0730848c74268ffffffffc4e2f8f2c1',
                                    '488b7768480fa3f0730848c74768ffffffffc4e2f8f2c2')
        target=at+28+int.from_bytes(block[24:28],'little',signed=True)
        # The JMP opcode is byte 23; its four-byte displacement follows it.
        assert block[23]==0xe9
        matches=[(name,f) for name,f in functions if f['addr']<=target<f['addr']+f['size']]
        assert len(matches)==1,(hex(target),matches)
        name,f=matches[0];label='rlfence:'+block[:24].hex()+':'+name+'+'+hex(target-f['addr'])
        labels[at]=label;records.append(dict(address=hex(at),return_to=name,offset=target-f['addr'],bytes=block[:24].hex()))
    addresses={**binary.address_name,**labels}
    for _,f in functions:
        for index,line in enumerate(f['ins']):
            at=f['addr']+int(line.split()[0],16);raw,asm=binary.instructions[at]
            if not any(int(ref[1],16) in labels for ref in audit.REFERENCE.finditer(asm)):continue
            value=audit.normalize_asm(asm,f['addr'],f['size'],binary.demangle,addresses)
            f['ins'][index]=f"{at-f['addr']:04x} [{len(raw):2}] "+' '.join(value.split())
    return records


def normalize_link_addresses(binary):
    """Resolve GOT relocations and interior code targets to their actual owner.

    Preserve relocation type, target and addend; never erase a GOT offset just
    because two instructions have the same opcode. Unresolved targets fail.
    """
    elf=Elf(binary.path)
    labels={}
    got=[(s[3],s[3]+s[5]) for name,s in zip(elf.names,elf.sections) if name.startswith('.got')]
    functions=sorted((f['addr'],f['addr']+f['size'],name) for name,rows in binary.groups.items() for f in rows)
    starts=[f[0] for f in functions]
    def code_label(target):
        if target in binary.address_name:return binary.address_name[target]
        i=bisect.bisect_right(starts,target)-1
        if i>=0 and target<functions[i][1]:
            return functions[i][2]+'+'+hex(target-functions[i][0])
    for rels in elf.relocs.values():
        for offset,kind,target,addend in rels:
            if not any(a<=offset<b for a,b in got):continue
            if kind==8:
                name=code_label(addend)
                if name:labels[offset]='got:RELATIVE:'+name
            elif kind==6:
                labels[offset]='got:GLOB_DAT:'+target['name']+'+'+str(addend)
    for name,rows in binary.groups.items():
        for f in rows:
            for i,line in enumerate(f['ins']):
                at=f['addr']+int(line.split()[0],16);raw,asm=binary.instructions[at]
                refs=list(audit.REFERENCE.finditer(asm))
                if len(refs)!=1:continue
                target=int(refs[0][1],16)
                label=labels.get(target)
                # Resolve an anonymous padding label only if it lies inside a
                # real function; the offset and every instruction byte survive.
                if not label and re.match(r'(?:call|jmp|j[a-z]+)\s',asm) and 'pad_' in refs[0][2]:
                    label=code_label(target)
                if label:
                    value=audit.normalize_asm(asm,f['addr'],f['size'],binary.demangle,
                                              {**binary.address_name,target:label})
                    f['ins'][i]=f"{at-f['addr']:04x} [{len(raw):2}] "+' '.join(value.split())
    return labels


def strict_side(binary, out):
    """strict6single: the strict engine and the boot selector live in .tomokv_strict.* sections.

    Remove those bodies from the compared inventory (record them separately). A default body
    placed there by mistake shows up as removed from the default side, and a strict body placed
    in .text as added, so the whole-default comparison keeps its power.
    """
    elf = Elf(binary.path)
    ranges = [(s[3], s[3] + s[5], name) for name, s in zip(elf.names, elf.sections)
              if name.startswith('.tomokv_strict.') and s[5]]
    if not ranges:
        return dict(sections=[], functions=0, selector=[])
    moved = []
    for name in list(binary.groups):
        rows = binary.groups[name]
        keep = [f for f in rows if not any(a <= f['addr'] < b for a, b, _ in ranges)]
        gone = [f for f in rows if f not in keep]
        moved.extend((name, f) for f in gone)
        if keep: binary.groups[name] = keep
        else: del binary.groups[name]
    namespaces = ('tomo_strict::', 'tomo_strict_db0::')
    selector = sorted({n for n, _ in moved if not any(ns in n for ns in namespaces)
                       and ('tomokv_' in n or 'strict_engine' in n or 'run_strict_engine' in n)})
    (out / 'strict-side-functions.tsv').write_text('address\tsize\tfunction\n' + ''.join(
        f"{f['addr']:#x}\t{f['size']}\t{n}\n" for n, f in sorted(moved, key=lambda x: x[1]['addr'])))
    return dict(sections=[dict(name=n, start=hex(a), size=b - a) for a, b, n in ranges],
                functions=len(moved),
                in_strict_namespaces=sum(any(ns in n for ns in namespaces) for n, _ in moved),
                selector=selector)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--pre', required=True)
    p.add_argument('--post', required=True)
    p.add_argument('--output', required=True)
    p.add_argument('--whole-default', action='store_true',
                   help='879648e615 contract: every default function except the boot selection '
                        '(main and the hand-off or selector); the strict side is inventoried apart')
    a = p.parse_args()
    normalization_controls()
    out = Path(a.output); out.mkdir(parents=True, exist_ok=True)
    canonical = audit.canonical
    def names(name):
        name = canonical(name)
        if a.whole_default:return name
        return re.sub(r'(::(?:r7_)?parse_and_dispatch)<(true|false), (\d+u), false>',
                      r'\1<\2, \3>', name)
    audit.canonical = names
    audit.LiteralPools = StrictLiteralPools
    pre, post = [audit.Binary(path, out, literal_pools=True) for path in (a.pre, a.post)]
    for binary in (pre,post):
        assert audit.digest(binary.path)==binary.sha256,'binary changed during audit; finish the build first'
    for binary in (pre,post):normalize_link_addresses(binary)
    sides = {label: strict_side(binary, out) for label, binary in (('pre', pre), ('post', post))}
    (out/'strict-side.json').write_text(json.dumps(sides, indent=2)+'\n')
    islands={str(b.path):normalize_fence_islands(b) for b in (pre,post)}
    (out/'rlfence-islands.json').write_text(json.dumps(islands,indent=2)+'\n')
    rows = []
    alignment = []
    for name in sorted(pre.groups.keys() | post.groups.keys()):
        before = sorted(pre.groups.get(name, []), key=lambda f: f['addr'])
        after = sorted(post.groups.get(name, []), key=lambda f: f['addr'])
        size_a = sum(f['size'] for f in before); size_b = sum(f['size'] for f in after)
        equal = len(before) == len(after) and all(
            x['ins'] == y['ins'] and x['encodings'] == y['encodings'] for x,y in zip(before,after))
        for old,new in zip(before,after):
            alignment.append(dict(name=name, pre=hex(old['addr']), post=hex(new['addr']),
                                  pre_mod64=old['addr']%64, post_mod64=new['addr']%64,
                                  delta_mod64=(new['addr']-old['addr'])%64))
        for old in before[len(after):]:
            alignment.append(dict(name=name,pre=hex(old['addr']),post=None,
                                  pre_mod64=old['addr']%64,post_mod64=None,delta_mod64=None))
        for new in after[len(before):]:
            alignment.append(dict(name=name,pre=None,post=hex(new['addr']),
                                  pre_mod64=None,post_mod64=new['addr']%64,delta_mod64=None))
        unmatched=list(after); matched=0
        for old in before:
            for index,new in enumerate(unmatched):
                if old['ins']==new['ins'] and old['encodings']==new['encodings']:
                    unmatched.pop(index);matched+=1;break
        rows.append(dict(name=name, pre_size=size_a, post_size=size_b, delta=size_b-size_a,
                         pre_clones=len(before), post_clones=len(after), matched_pre_clones=matched, equal=equal))
        if not equal and before and after:
            tag = str(len(rows))
            (out / ('function-' + tag + '.diff')).write_text(''.join(difflib.unified_diff(
                [s+' | '+e+'\n' for f in before for s,e in zip(f['ins'],f['encodings'])],
                [s+' | '+e+'\n' for f in after for s,e in zip(f['ins'],f['encodings'])], fromfile='PRE '+name, tofile='POST '+name)))
    (out/'functions.json').write_text(json.dumps(rows, indent=2)+'\n')
    changed = [r for r in rows if not r['equal']]
    (out/'changed-functions.tsv').write_text('pre_bytes\tpost_bytes\tdelta\tfunction\n'+''.join(
        f"{r['pre_size']}\t{r['post_size']}\t{r['delta']:+d}\t{r['name']}\n" for r in changed))
    parsers = [r for r in rows if 'parse_and_dispatch' in r['name'] and r['pre_size']
               and not re.search(r'parse_and_dispatch<(?:true|false), \d+u, true>', r['name'])]
    summary = dict(pre_sha256=pre.sha256, post_sha256=post.sha256, functions=len(rows),
                   equal=len(rows)-len(changed), changed=len(changed),
                   default_parsers=len(parsers), equal_default_parsers=sum(r['equal'] for r in parsers),
                   strict_side=sides)
    # The boot selection: main's wrapped call target (the two-executable hand-off before
    # strict6single, the in-process engine selector after it).
    allowed={'main','main.cold','tomokv_strict_handoff','tomokv_engine_select'}
    unexpected=[r['name'] for r in changed if r['name'] not in allowed]
    misaligned=[r for r in alignment if r['delta_mod64'] and r['name'] not in allowed]
    (out/'alignment.json').write_text(json.dumps(alignment,indent=2)+'\n')
    (out/'alignment.tsv').write_text('pre\tpost\tpre_mod64\tpost_mod64\tdelta_mod64\tfunction\n'+''.join(
        '\t'.join(str(r[k]) if r[k] is not None else '-' for k in
                  ('pre','post','pre_mod64','post_mod64','delta_mod64','name'))+'\n' for r in alignment))
    summary.update(alignment_functions=len(alignment), alignment_changed=len(misaligned),
                   alignment_added=sum(r['pre'] is None for r in alignment),
                   alignment_removed=sum(r['post'] is None for r in alignment))
    summary.update(whole_default=a.whole_default, differing_symbols=[r['name'] for r in changed],
                   unexpected_differing_symbols=unexpected)
    if a.whole_default:
        # Keep the historical 107-body lower bound and cover every parser the
        # 1.2 baseline actually emits (120, including helpers and clones).
        assert len(parsers)>=107,'default parser inventory shrank below 107'
        assert {r['name'] for r in parsers}=={r['name'] for r in rows if 'parse_and_dispatch' in r['name']
            and r['post_size'] and not re.search(r'parse_and_dispatch<(?:true|false), \d+u, true>',r['name'])}
        import r7shadow_noop
        # The R7 witness proves which local clones are armed-only before using
        # its frozen inventory. Keep ALL bodies in the whole-function proof.
        complete=dict(post.groups)
        try:
            r7shadow_noop.off_roles(post,shared=True)
            summary['r7_inventory']=dict(r7shadow_noop.v11_inventory(post))
        finally:post.groups=complete
    for binary in (pre,post):
        assert audit.digest(binary.path)==binary.sha256,'binary changed during audit; finish the build first'
    (out/'summary.json').write_text(json.dumps(summary, indent=2)+'\n')
    print(json.dumps(summary), flush=True)
    for r in parsers:
        if not r['equal']: print('FAIL parser identity', r['pre_size'], r['post_size'], r['name'])
    return 0 if all(r['equal'] for r in parsers) and (not a.whole_default or (not unexpected and not misaligned)) else 1


if __name__ == '__main__': raise SystemExit(main())
