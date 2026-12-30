#!/usr/bin/env python3
"""Generate the one executable's linker script from the toolchain's own default script.

Input: the output of `$(CXX) $(CXXFLAGS) -Wl,--verbose` for a trivial program linked with the
same driver flags (the default PIE script between the ===== lines). Output: that script with
the strict engine (objects under strict-engine/) and the boot selector (db0 strict_boot.o)
taken out of every default output section and placed after it:

  - code and its .rlfence islands after .fini; default .rlfence stays right after .text
    (where the default script's orphan placement puts it);
  - constants (and main.o's .strictboot descriptor) after .rodata;
  - thread-locals first in the TLS block, a whole number of pages: every default TP (%fs)
    offset and the TLS alignment are unchanged; each thread's static TLS grows by whole pages;
  - static initializers out of .init_array (and, in sanitizer images, module destructors out of
    .fini_array), into __tomokv_strict_{init,fini}_array_{start,end}: the selector runs and
    registers them only when --strict-order 1 starts the engine;
  - the selector's code and constants move with the engine; its writable data (none in release
    images; sanitizer metadata otherwise) and constructors stay with the default objects;
  - relocated read-only data after .got, padded so that it plus the GOT slots only the strict
    engine needs (SIZEOF(.got) - __tomokv_default_got_size, the default-only link's .got) is a
    whole number of pages, including any alignment before the strict read-only data;
  - writable data after .data (whole pages) and .bss after .bss.

Unwind tables stay in the one .eh_frame (strict FDEs follow the default ones) and exception
tables in .gcc_except_table after the default ones; default code reads neither. Every default
input-section rule is otherwise byte-for-byte the toolchain's. Fails closed when an anchor is
not found exactly once (a different binutils script shape needs a deliberate update).
"""
import argparse
from pathlib import Path
import re
import sys

STRICT = '*strict-engine/* *db0/src/core/strict_boot.o'
ENGINE = '*strict-engine/*'
SELECTOR = '*db0/src/core/strict_boot.o'


def extract(verbose):
    parts = re.split(r'^={20,}\s*$', verbose, flags=re.M)
    if len(parts) < 3:
        raise SystemExit('ldscript: no default linker script in the --verbose output')
    return parts[1].strip('\n') + '\n'


def replace_once(text, old, new, what):
    count = text.count(old)
    if count != 1:
        raise SystemExit(f'ldscript: anchor for {what} found {count} times')
    return text.replace(old, new)


def exclude(line, files=STRICT):
    """Prefix one default input-section rule with the strict-file exclusion."""
    indent = line[:len(line) - len(line.lstrip())]
    body = line.strip()
    if body.startswith('KEEP (') and body.endswith(')'):
        inner = body[len('KEEP ('):-1]
        return f'{indent}KEEP (EXCLUDE_FILE ({files}) {inner})'
    assert body.startswith('*('), body
    return f'{indent}EXCLUDE_FILE ({files}) {body}'


def patch(script):
    out = script
    # Code: exclude strict inputs from .text; keep the default .rlfence islands right after .text.
    text_rules = ['    *(.text.unlikely .text.*_unlikely .text.unlikely.*)',
                  '    *(.text.exit .text.exit.*)',
                  '    *(.text.startup .text.startup.*)',
                  '    *(.text.hot .text.hot.*)',
                  '    *(SORT(.text.sorted.*))',
                  '    *(.text .stub .text.* .gnu.linkonce.t.*)']
    for rule in text_rules:
        out = replace_once(out, rule + '\n', exclude(rule) + '\n', rule.strip())
    fini = '''  .fini           :
  {
    KEEP (*(SORT_NONE(.fini)))
  }
'''
    strict_text = f'''  .tomokv_strict.text :
  {{
    {ENGINE}(.text.unlikely .text.*_unlikely .text.unlikely.*)
    {SELECTOR}(.text.unlikely .text.*_unlikely .text.unlikely.*)
    {ENGINE}(.text.exit .text.exit.*)
    {ENGINE}(.text.startup .text.startup.*)
    {ENGINE}(.text.hot .text.hot.*)
    {ENGINE}(SORT(.text.sorted.*))
    {ENGINE}(.text .stub .text.* .gnu.linkonce.t.*)
    {SELECTOR}(.text .stub .text.* .gnu.linkonce.t.*)
    {ENGINE}(.rlfence)
  }}
'''
    out = replace_once(out, fini, '  .rlfence        : { EXCLUDE_FILE (' + STRICT + ') *(.rlfence) }\n'
                       + fini + strict_text, '.fini')
    # Constants.
    rodata = '  .rodata         : { *(.rodata .rodata.* .gnu.linkonce.r.*) }\n'
    out = replace_once(out, rodata,
        f'  .rodata         : {{ EXCLUDE_FILE ({STRICT}) *(.rodata .rodata.* .gnu.linkonce.r.*) }}\n'
        f'  .tomokv_strict.rodata :\n  {{\n'
        f'    {ENGINE}(.rodata .rodata.* .gnu.linkonce.r.*)\n'
        f'    {SELECTOR}(.rodata .rodata.* .gnu.linkonce.r.*)\n'
        f'    *(.strictboot)\n  }}\n', '.rodata')
    # Thread-locals: a whole-page prefix of the TLS block, before the default .tdata.
    tdata = '''  .tdata	  :
   {
     PROVIDE_HIDDEN (__tdata_start = .);
     *(.tdata .tdata.* .gnu.linkonce.td.*)
   }
'''
    strict_tls = f'''  .tomokv_strict.tdata :
  {{
    __tomokv_strict_tls_start = .;
    {ENGINE}(.tdata .tdata.* .gnu.linkonce.td.*)
    {ENGINE}(.tbss .tbss.* .gnu.linkonce.tb.*)
    . = __tomokv_strict_tls_start + ALIGN(. - __tomokv_strict_tls_start, 4096);
  }}
'''
    out = replace_once(out, tdata, strict_tls + tdata, '.tdata')
    # Static initializers: never in .init_array.
    for rule in ('    KEEP (*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))',
                 '    KEEP (*(.init_array EXCLUDE_FILE (*crtbegin.o *crtbegin?.o *crtend.o *crtend?.o ) .ctors))',
                 '    KEEP (*(SORT_BY_INIT_PRIORITY(.fini_array.*) SORT_BY_INIT_PRIORITY(.dtors.*)))',
                 '    KEEP (*(.fini_array EXCLUDE_FILE (*crtbegin.o *crtbegin?.o *crtend.o *crtend?.o ) .dtors))'):
        out = replace_once(out, rule + '\n', exclude(rule, ENGINE) + '\n', rule.strip())
    relro = ('  .data.rel.ro : { *(.data.rel.ro.local* .gnu.linkonce.d.rel.ro.local.*) '
             '*(.data.rel.ro .data.rel.ro.* .gnu.linkonce.d.rel.ro.*) }\n')
    out = replace_once(out, relro,
        f'  .data.rel.ro : {{ EXCLUDE_FILE ({ENGINE}) *(.data.rel.ro.local* .gnu.linkonce.d.rel.ro.local.*) '
        f'EXCLUDE_FILE ({ENGINE}) *(.data.rel.ro .data.rel.ro.* .gnu.linkonce.d.rel.ro.*) }}\n', '.data.rel.ro')
    got = '  .got            : { *(.got.plt) *(.igot.plt) *(.got) *(.igot) }\n'
    strict_relro = f'''  .tomokv_strict.init_array :
  {{
    PROVIDE_HIDDEN (__tomokv_strict_init_array_start = .);
    KEEP ({ENGINE}(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
    KEEP ({ENGINE}(.init_array .ctors))
    PROVIDE_HIDDEN (__tomokv_strict_init_array_end = .);
  }}
  __tomokv_strict_got_growth = SIZEOF(.tomokv_strict.init_array)
                               ? SIZEOF(.got) - __tomokv_default_got_size : 0;
  .tomokv_strict.fini_array :
  {{
    PROVIDE_HIDDEN (__tomokv_strict_fini_array_start = .);
    KEEP ({ENGINE}(SORT_BY_INIT_PRIORITY(.fini_array.*) SORT_BY_INIT_PRIORITY(.dtors.*)))
    KEEP ({ENGINE}(.fini_array .dtors))
    PROVIDE_HIDDEN (__tomokv_strict_fini_array_end = .);
  }}
  .tomokv_strict.data.rel.ro :
  {{
    __tomokv_strict_relro_start = .;
    /* Include alignment gaps before and between the strict arrays and this section.
       Summing their sizes alone can move the default GOT by a whole alignment unit. */
    __tomokv_strict_relro_prefix = ABSOLUTE(.) - ADDR(.got) - SIZEOF(.got)
                                   + __tomokv_strict_got_growth;
    {ENGINE}(.data.rel.ro.local* .gnu.linkonce.d.rel.ro.local.*)
    {ENGINE}(.data.rel.ro .data.rel.ro.* .gnu.linkonce.d.rel.ro.*)
    . = __tomokv_strict_relro_start
        + ALIGN(. - __tomokv_strict_relro_start + __tomokv_strict_relro_prefix, 4096)
        - __tomokv_strict_relro_prefix;
  }}
'''
    out = replace_once(out, got, got + strict_relro, '.got')
    # Writable data and .bss.
    out = replace_once(out, '    *(.data .data.* .gnu.linkonce.d.*)\n',
                       f'    EXCLUDE_FILE ({ENGINE}) *(.data .data.* .gnu.linkonce.d.*)\n', '.data rule')
    data1 = '  .data1          : { *(.data1) }\n'
    out = replace_once(out, data1, f'''  .tomokv_strict.data :
  {{
    __tomokv_strict_data_start = .;
    {ENGINE}(.data .data.* .gnu.linkonce.d.*)
    . = __tomokv_strict_data_start + ALIGN(. - __tomokv_strict_data_start, 4096);
  }}
''' + data1, '.data1')
    out = replace_once(out, '   *(.bss .bss.* .gnu.linkonce.b.*)\n',
                       f'   EXCLUDE_FILE ({ENGINE}) *(.bss .bss.* .gnu.linkonce.b.*)\n', '.bss rule')
    out = replace_once(out, '   *(COMMON)\n', f'   EXCLUDE_FILE ({ENGINE}) *(COMMON)\n', 'COMMON rule')
    lbss = '  .lbss   :\n'
    out = replace_once(out, lbss, f'''  .tomokv_strict.bss :
  {{
    {ENGINE}(.bss .bss.* .gnu.linkonce.b.*)
    {ENGINE}(COMMON)
  }}
''' + lbss, '.lbss')
    discard = re.search(r'^  /DISCARD/ : \{ (.*) \}\n', out, flags=re.M)
    if not discard or out.count('/DISCARD/') != 1:
        raise SystemExit('ldscript: anchor for /DISCARD/ not found exactly once')
    out = out.replace(discard[0], '  /DISCARD/ : { ' + discard[1] +
                      f' {ENGINE}(.exbatch_pad) {ENGINE}(.lbplanner_gates) }}\n')
    # An image linked without the engine resolves the selector's call to its refusal.
    out = replace_once(out, '\nSECTIONS\n{\n',
                       '\nPROVIDE_HIDDEN (tomokv_strict_main = tomokv_strict_engine_absent);\nSECTIONS\n{\n',
                       'SECTIONS')
    header = ('/* Generated by tools/strict_engine_ldscript.py from the toolchain default script.\n'
              '   Offline-tool records (.exbatch_pad, .lbplanner_gates) of the strict engine are\n'
              '   discarded: they describe default code only. */\n')
    return header + out


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('verbose', type=Path, help='output of $(CXX) -Wl,--verbose for a trivial link')
    p.add_argument('output', type=Path)
    a = p.parse_args()
    script = patch(extract(a.verbose.read_text()))
    a.output.write_text(script)
    print(f'ldscript: {a.output} ({len(script.splitlines())} lines)', file=sys.stderr)


if __name__ == '__main__':
    main()
