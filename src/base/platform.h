// What the sources take for granted about the target. The strict bridge uses LP64 ELF symbols,
// Slice packs two little-endian words, and scheduling relies on x86 store order and on the
// compiler's double-width integers. hw_facts.h compares the compiled vector instructions with the
// CPU at boot.
#pragma once
#if !defined(__x86_64__) || !defined(__ELF__) || !defined(__LP64__) || \
    __SIZEOF_POINTER__ != 8 || __SIZEOF_LONG__ != 8 || __SIZEOF_SIZE_T__ != 8 || \
    __SIZEOF_INT128__ != 16 || __CHAR_BIT__ != 8 || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "TomoKV requires little-endian x86-64 LP64 ELF with 128-bit integer support"
#endif
