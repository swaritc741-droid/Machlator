#!/usr/bin/env python3
"""Convert an AArchX .s file (Mach-O assembler syntax) into ELF syntax.

- drops the leading underscore from Mach-O symbols (_ocerz_... -> ocerz_...,
  _m32_... -> m32_...)
- turns @PAGE / @PAGEOFF relocations into plain / :lo12: (the linker resolves
  both for ELF, after the symbol's @PAGE form is gone)
- marks the leaf entry points hidden, because they are called from translated
  blocks rather than from other shared objects
"""
import re
import sys

LEAF_NAMES = [
    'ocerz_leaf_lo', 'ocerz_leaf_hi', 'ocerz_leaf_strlen', 'ocerz_leaf_strnlen',
    'ocerz_leaf_strcmp', 'ocerz_leaf_strncmp', 'ocerz_leaf_memcmp', 'ocerz_leaf_strchr',
    'ocerz_leaf_memchr', 'ocerz_leaf_memmove', 'ocerz_leaf_memset', 'ocerz_leaf_call',
    'ocerz_leaf_declined',
]


def convert(text: str) -> str:
    # PAGEOFF before PAGE: the latter is a prefix of the former
    t = text
    for m in re.finditer(r'(_?[A-Za-z_][A-Za-z0-9_]*)@PAGEOFF', t):
        pass
    t = re.sub(r'(_?[A-Za-z_][A-Za-z0-9_]*)@PAGEOFF', r':lo12:\1', t)
    t = re.sub(r'(_?[A-Za-z_][A-Za-z0-9_]*)@PAGE', r'\1', t)
    # Mach-O symbols carry a leading underscore; ELF ones do not
    t = re.sub(r'(?<![\w])_([a-z][A-Za-z0-9_]+)', r'\1', t)
    # Mach-O-only directives that have no ELF meaning here
    t = re.sub(r'^\s*\.section\s+__TEXT,__text[^\n]*$', '    .text', t, flags=re.M)
    t = re.sub(r'^\s*\.section\s+__TEXT,__[a-z_]+[^\n]*$', '    .text', t, flags=re.M)
    t = re.sub(r'^\s*\.alt_entry\s+\S+.*$', '', t, flags=re.M)
    t = re.sub(r'^\s*\.subsections_via_symbols\s*$', '', t, flags=re.M)
    # leaf entry points are internal to the library
    for n in LEAF_NAMES:
        t = t.replace(f'.globl {n}\n', f'.globl {n}\n.hidden {n}\n')
    # every global in these files is internal to the library
    t = re.sub(r'^\.globl\s+([A-Za-z_][A-Za-z0-9_]*)\s*$', r'.globl \1\n.hidden \1', t, flags=re.M)
    return t


if __name__ == '__main__':
    src, dst = sys.argv[1], sys.argv[2]
    open(dst, 'w').write(convert(open(src).read()))
