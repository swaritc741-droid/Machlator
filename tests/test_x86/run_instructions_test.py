#!/usr/bin/env python3
"""Every instruction an Intel Mac program may use (whole numbers, x87, MMX, SSE to SSE4.2), run by the translator under qemu
and by the processor of this PC (WSL on x86-64), on the same data; the registers, flags and memory after it are compared.

    python tests/test_x86/run_instructions_test.py [regular expression on the instruction] [--interp]

--interp: by the translator's interpreter instead of its translations. NaNs count as equal whatever their sign and payload
(arm64's rules, a known difference), the approximations (rcpps, rsqrtps) when they are within their documented error (and of
a denormal number whatever they are: x86 takes it for nought there, arm64 does not), and flags an instruction leaves undefined are not looked at."""
import argparse
import math
import os
import pathlib
import random
import re
import struct
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from run_core_test import NDK, QEMU, wsl  # noqa: E402
from run_runtime_test import build_bench, run  # noqa: E402

CF, PF, AF, ZF, SF, OF = 1, 4, 16, 64, 128, 0x800
ALL = CF | PF | AF | ZF | SF | OF
STATE = 256  # xmm0-3 at 0, rax rcx rdx rbx at 64, flags 96, rsi 104, rdi 112, memory 128..255 (rsi at 128, rdi at 192)
SETS = 12

TESTS = []  # (text, kind, flags to compare, prepare)


def add(text, kind="i", flags=ALL, sets="all"):
    TESTS.append((text, kind, flags, sets))


def both(ops, kind="i", flags=ALL, mem="(%rsi)"):
    for op in ops.split():
        add(f"{op} %xmm1, %xmm0", kind, flags)
        add(f"{op} {mem}, %xmm0", kind, flags)


def instructions():
    for t, k in (("ps", "s"), ("pd", "d")):
        both(" ".join(o + t for o in "add sub mul div min max sqrt addsub hadd hsub".split()), k)
        both(" ".join(o + t for o in "and andn or xor unpckl unpckh".split()), "i")
        for i in range(8):
            both(f"cmp{t}", "i")
            TESTS[-2:] = [(x[0].replace(f"cmp{t} ", f"cmp{t} ${i}, "), *x[1:]) for x in TESTS[-2:]]
        for i in (0, 1, 2, 3, 4, 8, 11):
            for op in ("round" + t,):
                add(f"{op} ${i}, %xmm1, %xmm0", k)
        for i in (0x00, 0x1B, 0xB4, 0xE4, 0xFF):
            add(f"shuf{t} ${i & (255 if t == 'ps' else 3)}, %xmm1, %xmm0")
            add(f"blend{t} ${i & (15 if t == 'ps' else 3)}, %xmm1, %xmm0")
        for i in (0xFF, 0x71, 0x31, 0x3F, 0x7F, 0x18):
            add(f"dp{t} ${i}, %xmm1, %xmm0", k + "~")
        both("blendv" + t)
    for t, k, m in (("ss", "s", "(%rsi)"), ("sd", "d", "(%rsi)")):
        both(" ".join(o + t for o in "add sub mul div min max sqrt".split()), k)
        both(f"ucomi{t} comi{t}")
        for i in range(8):
            add(f"cmp{t} ${i}, %xmm1, %xmm0")
        for i in (0, 1, 2, 3, 4, 8, 11):
            add(f"round{t} ${i}, %xmm1, %xmm0", k)
        for r, s in (("eax", ""), ("rax", "q")):
            add(f"cvt{t}2si{s} %xmm1, %{r}")
            add(f"cvtt{t}2si{s} %xmm1, %{r}")
            add(f"cvtt{t}2si{s} (%rsi), %{r}")
        add(f"cvtsi2{t}l %ecx, %xmm0", k)
        add(f"cvtsi2{t}q %rcx, %xmm0", k)
        add(f"cvtsi2{t}l (%rsi), %xmm0", k)
        add(f"cvtsi2{t}q (%rsi), %xmm0", k)
    both("rcpps rsqrtps rcpss rsqrtss", "a")
    both("cvtss2sd cvtps2pd cvtdq2pd", "d")
    both("cvtsd2ss cvtpd2ps cvtdq2ps", "s")
    both("cvtps2dq cvttps2dq cvtpd2dq cvttpd2dq movshdup movsldup movddup")
    both("""paddb paddw paddd paddq paddsb paddsw paddusb paddusw psubb psubw psubd psubq psubsb psubsw psubusb psubusw pmullw pmulhw
        pmulhuw pmuludq pmaddwd pavgb pavgw pminub pminsw pmaxub pmaxsw psadbw pand pandn por pxor pcmpeqb pcmpeqw pcmpeqd pcmpgtb
        pcmpgtw pcmpgtd packsswb packssdw packuswb punpcklbw punpcklwd punpckldq punpcklqdq punpckhbw punpckhwd punpckhdq
        punpckhqdq psllw pslld psllq psrlw psrld psrlq psraw psrad pshufb phaddw phaddd phaddsw phsubw phsubd phsubsw pmaddubsw
        pmulhrsw psignb psignw psignd pabsb pabsw pabsd packusdw pcmpeqq pmuldq pmulld pminsb pminsd pminuw pminud pmaxsb pmaxsd
        pmaxuw pmaxud phminposuw ptest pblendvb pcmpgtq pmovsxbw pmovsxbd pmovsxbq pmovsxwd pmovsxwq pmovsxdq pmovzxbw pmovzxbd
        pmovzxbq pmovzxwd pmovzxwq pmovzxdq""")
    for i in (0, 1, 7, 15, 16, 31, 32, 63, 64, 200):
        for op in "psllw pslld psllq psrlw psrld psrlq psraw psrad".split():
            add(f"{op} ${i}, %xmm0")
    for i in (0, 1, 5, 8, 15, 16, 200):
        add(f"pslldq ${i}, %xmm0")
        add(f"psrldq ${i}, %xmm0")
        add(f"palignr ${i}, %xmm1, %xmm0")
        add(f"palignr ${i + 14}, (%rsi), %xmm0")
    for i in (0x00, 0x1B, 0xE4, 0xB1, 0x4E, 0xFF, 0x93):
        for op in "pshufd pshuflw pshufhw pblendw".split():
            add(f"{op} ${i}, %xmm1, %xmm0")
            add(f"{op} ${i}, (%rsi), %xmm0")
        add(f"insertps ${i}, %xmm1, %xmm0")
        add(f"insertps ${i}, (%rsi), %xmm0")
        add(f"mpsadbw ${i & 7}, %xmm1, %xmm0")
    for i in list(range(0, 128, 3)):
        add(f"pcmpistri ${i}, %xmm1, %xmm0")
        add(f"pcmpistrm ${i}, %xmm1, %xmm2")
        add(f"movl $5, %eax; movl $-9, %edx; pcmpestri ${i}, %xmm1, %xmm2")
        add(f"movl $16, %eax; movl $3, %edx; pcmpestrm ${i}, %xmm1, %xmm2")
    for i in (0, 1, 3, 7, 13):
        for op, n in (("b", 16), ("w", 8), ("d", 4), ("q", 2)):
            r = "%rax" if op == "q" else "%eax"
            add(f"pextr{op} ${i % n}, %xmm0, {r}")
            add(f"pextr{op} ${i % n}, %xmm0, (%rsi)")
            add(f"pinsr{op} ${i % n}, {'%rcx' if op == 'q' else '%ecx'}, %xmm0")
            add(f"pinsr{op} ${i % n}, (%rsi), %xmm0")
        add(f"extractps ${i % 4}, %xmm0, %eax")
        add(f"extractps ${i % 4}, %xmm0, 4(%rsi)")
    for op in "movmskps movmskpd pmovmskb".split():
        add(f"{op} %xmm1, %eax")
    for op in "movaps movapd movdqa movups movupd movdqu".split():
        for form in ("%xmm1, %xmm0", "(%rsi), %xmm0", "%xmm1, 16(%rsi)"):
            add(f"{op} {form}")
    for op in "movups movupd movdqu".split():
        add(f"{op} 3(%rsi), %xmm0")
        add(f"{op} %xmm1, 5(%rsi)")
    for op in ("movss", "movsd", "movq"):
        for form in ("%xmm1, %xmm0", "4(%rsi), %xmm0", "%xmm1, 4(%rsi)"):
            add(f"{op} {form}")
    for op in "movlps movhps movlpd movhpd".split():
        add(f"{op} (%rsi), %xmm0")
        add(f"{op} %xmm1, (%rsi)")
    for text in ("movhlps %xmm1, %xmm0", "movlhps %xmm1, %xmm0", "lddqu 1(%rsi), %xmm0", "movd %ecx, %xmm0", "movd %xmm0, %eax",
                 "movd (%rsi), %xmm0", "movd %xmm1, (%rsi)", "movq %rcx, %xmm0", "movq %xmm0, %rax", "movntps %xmm1, (%rsi)",
                 "movntpd %xmm1, (%rsi)", "movntdq %xmm1, (%rsi)", "movntil %ecx, (%rsi)", "movntiq %rcx, (%rsi)",
                 "movntdqa (%rsi), %xmm0", "maskmovdqu %xmm1, %xmm0", "maskmovdqu %xmm0, %xmm0", "addq $3, %rdi; maskmovdqu %xmm1, %xmm2"):
        add(text)

    # MMX: mm0 and mm1 from the state, mm0 back; the instructions of SSSE3 have this form too
    mmx = "movq (%rsi), %mm0; movq 8(%rsi), %mm1; {}; movq %mm0, 16(%rsi); emms"
    for op in """paddb paddw paddd paddq paddsb paddsw paddusb paddusw psubb psubw psubd psubq psubsb psubsw psubusb psubusw pmullw pmulhw
            pmulhuw pmuludq pmaddwd pavgb pavgw pminub pminsw pmaxub pmaxsw psadbw pand pandn por pxor pcmpeqb pcmpeqw pcmpeqd pcmpgtb
            pcmpgtw pcmpgtd packsswb packssdw packuswb punpcklbw punpcklwd punpckldq punpckhbw punpckhwd punpckhdq psllw pslld psllq
            psrlw psrld psrlq psraw psrad pshufb phaddw phaddd phaddsw phsubw phsubd phsubsw pmaddubsw pmulhrsw psignb psignw psignd
            pabsb pabsw pabsd""".split():
        add(mmx.format(f"{op} %mm1, %mm0"))
        add(mmx.format(f"{op} 24(%rsi), %mm0"))
    for op in "psllw pslld psllq psrlw psrld psrlq psraw psrad".split():
        for i in (1, 9, 40):
            add(mmx.format(f"{op} ${i}, %mm0"))
    for text in ("pshufw $0x1b, %mm1, %mm0", "palignr $3, %mm1, %mm0", "pinsrw $2, %ecx, %mm0", "pextrw $1, %mm1, %eax", "pmovmskb %mm1, %eax",
                 "movd %ecx, %mm0", "movd %mm1, %eax", "movq %rcx, %mm0", "movq %mm1, %rax", "movq2dq %mm1, %xmm0", "movdq2q %xmm1, %mm0",
                 "movntq %mm1, 32(%rsi)", "maskmovq %mm1, %mm0", "cvtps2pi %xmm1, %mm0", "cvttps2pi %xmm1, %mm0", "cvtpd2pi %xmm1, %mm0",
                 "cvttpd2pi %xmm1, %mm0"):
        add(mmx.format(text))
    add(mmx.format("cvtpi2ps %mm1, %xmm0"), "s")
    add(mmx.format("cvtpi2pd %mm1, %xmm0"), "d")

    # whole numbers, all sizes
    sizes = (("b", "%cl", "%al"), ("w", "%cx", "%ax"), ("l", "%ecx", "%eax"), ("q", "%rcx", "%rax"))
    logic = ALL & ~AF
    for s, src, dst in sizes:
        for op in "add adc sub sbb cmp and or xor test".split():
            fl = logic if op in ("and", "or", "xor", "test") else ALL
            add(f"{op}{s} {src}, {dst}", "i", fl)
            add(f"{op}{s} {src}, (%rsi)", "i", fl)
            if op != "test":
                add(f"{op}{s} (%rsi), {dst}", "i", fl)
            add(f"{op}{s} ${0x71 if s == 'b' else 0x1234}, {dst}", "i", fl)
            add(f"{op}{s} $-3, (%rsi)", "i", fl)
            if op not in ("cmp", "test"):
                add(f"lock; {op}{s} {src}, (%rsi)", "i", fl)
        for op in "inc dec neg not".split():
            add(f"{op}{s} {dst}")
            add(f"{op}{s} (%rsi)")
            add(f"lock; {op}{s} (%rsi)")
        for op in "mul imul".split():
            add(f"{op}{s} {src}", "i", CF | OF)
            add(f"{op}{s} (%rsi)", "i", CF | OF)
        if s != "b":
            add(f"imul{s} {src}, {dst}", "i", CF | OF)
            add(f"imul{s} (%rsi), {dst}", "i", CF | OF)
            add(f"imul{s} $-77, {src}, {dst}", "i", CF | OF)
            add(f"imul{s} $12345, (%rsi), {dst}", "i", CF | OF)
        d = {"b": "%dl", "w": "%dx", "l": "%edx", "q": "%rdx"}[s]
        prep = {"b": "movzbl %al, %eax; orb $1, %cl", "w": "xorl %edx, %edx; orw $1, %cx", "l": "xorl %edx, %edx; orl $1, %ecx",
                "q": "xorl %edx, %edx; orq $1, %rcx"}[s]
        add(f"{prep}; div{s} {src}", "i", 0)
        sign = {"b": "movsbw %al, %ax; movb $7, %cl", "w": "cwtd; movw $-7, %cx", "l": "cltd; movl $-7, %ecx", "q": "cqto; movq $-7, %rcx"}[s]
        add(f"{sign}; idiv{s} {src}", "i", 0)
        bits = {"b": 8, "w": 16, "l": 32, "q": 64}[s]
        for op in "shl shr sar rol ror rcl rcr".split():
            rotate = op[0] == "r"
            keep = (ALL if rotate else logic) & ~(AF if not rotate else 0)
            add(f"{op}{s} $1, {dst}", "i", keep)
            add(f"{op}{s} $1, (%rsi)", "i", keep)
            for n in (3, bits - 1, bits // 2):
                add(f"{op}{s} ${n}, {dst}", "i", keep & ~OF)
                add(f"{op}{s} ${n}, (%rsi)", "i", keep & ~OF)
            # by %cl: of every count; a count past the size of 8 and 16 bits leaves CF undefined for shifts
            add(f"{op}{s} %cl, {dst.replace('a', 'd') if s == 'b' else dst}", "i", keep & ~OF & (~CF if bits < 32 and not rotate else ~0))
            add(f"{op}{s} %cl, (%rsi)", "i", keep & ~OF & (~CF if bits < 32 and not rotate else ~0))
            add(f"movl $0, %ecx; {op}{s} %cl, {dst}", "i", keep)
        if s != "b":
            for op in "shld shrd".split():
                for n in (1, 7, bits - 1):
                    add(f"{op}{s} ${n}, {d}, {dst}", "i", logic & ~OF)
                    add(f"{op}{s} ${n}, {d}, (%rsi)", "i", logic & ~OF)
                add(f"andl $15, %ecx; {op}{s} %cl, {d}, {dst}", "i", logic & ~OF)
            for op in "bt bts btr btc".split():
                add(f"{op}{s} {src}, {dst}", "i", CF)
                add(f"{op}{s} $13, {dst}", "i", CF)
                add(f"{op}{s} $13, (%rsi)", "i", CF)
                add(f"movl $77, %ecx; {op}{s} {src}, (%rsi)", "i", CF)
                if op != "bt":
                    add(f"movl $-5, %ecx; movslq %ecx, %rcx; lock; {op}{s} {src}, 16(%rsi)", "i", CF)
            for op in "bsf bsr".split():
                add(f"{op}{s} {src}, {dst}", "i", ZF)
                add(f"{op}{s} (%rsi), {dst}", "i", ZF)
            add(f"popcnt{s} {src}, {dst}")
            add(f"popcnt{s} (%rsi), {dst}")
        add(f"xadd{s} {src}, {dst}")
        add(f"lock; xadd{s} {src}, (%rsi)")
        add(f"xchg{s} {src}, {dst}")
        add(f"xchg{s} {src}, (%rsi)")
        add(f"cmpxchg{s} {src}, {d}")
        add(f"lock; cmpxchg{s} {src}, (%rsi)")
        add(f"mov{s} (%rsi), {dst}; lock; cmpxchg{s} {src}, (%rsi)")
        add(f"crc32{s} {src}, {'%rax' if s == 'q' else '%eax'}")
        add(f"crc32{s} (%rsi), {'%rax' if s == 'q' else '%eax'}")
        for op in "movs stos lods cmps scas".split():
            for way in ("", "std; "):
                add(f"{way}{op}{s}")
                if op == "lods":
                    continue
                rep = "repe" if op in ("cmps", "scas") else "rep"
                add(f"{way}movl $3, %ecx; {rep}; {op}{s}")
                add(f"{way}movl $0, %ecx; {rep}; {op}{s}")
                if rep == "repe":
                    add(f"{way}movl $4, %ecx; repne; {op}{s}")
    add("lock; cmpxchg8b (%rsi)", "i", ZF)
    add("movl (%rsi), %eax; movl 4(%rsi), %edx; lock; cmpxchg8b (%rsi)", "i", ZF)
    add("lock; cmpxchg16b (%rsi)", "i", ZF)
    add("movq (%rsi), %rax; movq 8(%rsi), %rdx; lock; cmpxchg16b (%rsi)", "i", ZF)
    for c in "o no b ae e ne be a s ns p np l ge le g".split():
        add(f"set{c} %al")
        add(f"set{c} (%rsi)")
        add(f"cmov{c}w %cx, %ax")
        add(f"cmov{c}l %ecx, %eax")
        add(f"cmov{c}q (%rsi), %rax")
        add(f"j{c} 1f; incl %eax; 1: nop", "i", 0)
    for text in ("movsbw %cl, %ax", "movsbl %cl, %eax", "movsbq %cl, %rax", "movswl %cx, %eax", "movswq %cx, %rax", "movslq %ecx, %rax", "movzbw %cl, %ax",
                 "movzbl %cl, %eax", "movzwl %cx, %eax", "movsbl (%rsi), %eax", "movzwl (%rsi), %eax", "movslq (%rsi), %rax", "cbtw", "cwtl", "cltq",
                 "cwtd", "cltd", "cqto", "bswapl %eax", "bswapq %rax", "movb %ah, %cl", "movb %cl, %bh", "addb %ah, %dh", "movzbl %bh, %eax",
                 "xchgb %al, %ah", "sahf", "lahf", "stc", "clc", "cmc", "cmpl %ecx, %eax; cmc", "leaq 7(%rax,%rcx,4), %rdx", "leal -9(%rax,%rcx,8), %edx",
                 "leaw 3(%rcx), %ax", "pushq %rcx; popq %rax", "pushw %cx; popw %ax", "pushq $-5; popq %rax", "pushq (%rsi); popq 8(%rsi)",
                 "pushfq; popq %rax; andl $0xcd5, %eax", "movl %ecx, %eax", "movabsq $0x1122334455667788, %rax", "movq $-7, (%rsi)",
                 "enter $32, $0; movq %rbp, %rax; subq %rsp, %rax; leave", "movl $3, %ecx; 1: incl %eax; loop 1b",
                 "movl $3, %ecx; 1: incl %eax; cmpl $9, %ecx; loopne 1b", "xorl %ecx, %ecx; jrcxz 1f; incl %eax; 1: nop", "xlatb; nop",
                 "lfence", "mfence", "sfence", "pause", "prefetcht0 (%rsi)", "prefetchnta (%rsi)", "nopw 8(%rax,%rax)", "nopl (%rax)",
                 "movw %ds, %ax; movl $0, %eax"):
        if text.startswith("xlatb"):
            text = "movq %rsi, %rbx; andl $63, %eax; xlatb; xorl %ebx, %ebx"
        add(text, "i", 0 if "enter" in text or "loop" in text or "jrcxz" in text else ALL)
    for mode, name in ((0x1F80, "near"), (0x3F80, "down"), (0x5F80, "up"), (0x7F80, "zero")):  # MXCSR's rounding
        w = f"movl ${mode}, 32(%rsi); ldmxcsr 32(%rsi); {{}}; movl $0x1f80, 32(%rsi); ldmxcsr 32(%rsi)"
        for op, k in (("cvtsd2si %xmm1, %rax", "i"), ("cvtps2dq %xmm1, %xmm0", "i"), ("roundpd $4, %xmm1, %xmm0", "d"), ("divps %xmm1, %xmm0", "s"),
                      ("addsd %xmm1, %xmm0", "d"), ("cvtpd2ps %xmm1, %xmm0", "s"), ("sqrtpd %xmm1, %xmm0", "d")):
            add(w.format(op), k)
    add("stmxcsr (%rsi); andl $0xffc0, (%rsi)")

    # x87: two numbers in, the results out as doubles, the comparison's answers from the status word
    pair = "fldl 8(%rsi); fldl (%rsi); {}; fstpl 32(%rsi)"
    for op in "fadd fsub fsubr fmul fdiv fdivr".split():
        add(pair.format(f"{op} %st(1), %st") + "; fstpl 40(%rsi)", "xd")
        add(pair.format(f"{op}p") , "xd")
        add(f"fldl (%rsi); {op}s 16(%rsi); fstpl 32(%rsi)", "xd")
        add(f"fldl (%rsi); {op}l 16(%rsi); fstpl 32(%rsi)", "xd")
        add(f"fldl (%rsi); fi{op[1:]}l 16(%rsi); fstpl 32(%rsi)", "xd")
        add(f"fldl (%rsi); fi{op[1:]}s 16(%rsi); fstpl 32(%rsi)", "xd")
    for op in "fabs fchs fsqrt frndint fld1 fldz fldpi fldl2e fldl2t fldlg2 fldln2".split():
        extra = "; fstpl 40(%rsi)" if op.startswith("fld") else ""
        add(f"fldl (%rsi); {op}; fstpl 32(%rsi){extra}", "xd")
    for op in "fsin fcos fptan fsincos".split():
        add("fldl (%rsi); " + op + "; fstpl 32(%rsi)" + ("; fstpl 40(%rsi)" if op in ("fptan", "fsincos") else ""), "xd~", ALL, "small")
    for op in "fpatan fyl2x fscale fprem fprem1 fyl2xp1".split():
        last = "; fstpl 40(%rsi)" if op in ("fscale", "fprem", "fprem1") else ""
        add(pair.format(op) + last, "xd~", ALL, "small")
    add("fldl (%rsi); fmull 40(%rsi); f2xm1; fstpl 32(%rsi)", "xd~", ALL, "small")
    add("fldl (%rsi); fxtract; fstpl 32(%rsi); fstpl 40(%rsi)", "xd")
    for c in "b e be u nb ne nbe nu".split():
        add(pair.format(f"fcmov{c} %st(1), %st") + "; fstpl 40(%rsi)", "xd")
    for op in "fcomi fucomi fcomip fucomip".split():
        pops = "; fstpl 40(%rsi)" if op.endswith("p") else "; fstpl 40(%rsi); fstpl 48(%rsi)"
        add(f"fldl 8(%rsi); fldl (%rsi); {op} %st(1), %st{pops}", "xd", CF | PF | ZF)
    for op in "fcom fucom fcomp fucomp fcompp fucompp ftst fxam".split():
        n = 0 if op.endswith("pp") else 1 if op in ("fcomp", "fucomp") else 2
        add(f"fldl 8(%rsi); fldl (%rsi); {op}; fnstsw %ax; andl $0x4700, %eax" + "; fstpl 40(%rsi)" * n, "xd")
    for text in ("flds (%rsi); fstps 32(%rsi)", "fldt 32(%rsi); fstpt 48(%rsi)", "filds (%rsi); fistps 32(%rsi)", "fildl (%rsi); fistpl 32(%rsi)",
                 "fildll (%rsi); fistpll 32(%rsi)", "fldl (%rsi); fistps 32(%rsi)", "fldl (%rsi); fistpl 32(%rsi)", "fldl (%rsi); fistpll 32(%rsi)",
                 "fldl (%rsi); fisttps 32(%rsi)", "fldl (%rsi); fisttpl 32(%rsi)", "fldl (%rsi); fisttpll 32(%rsi)", "fldl (%rsi); fistl 32(%rsi); fstpl 40(%rsi)",
                 "fldl (%rsi); fstl 40(%rsi); fsts 32(%rsi); fstpl 48(%rsi)", "fldl (%rsi); fldl 8(%rsi); fxch; fstpl 32(%rsi); fstpl 40(%rsi)",
                 "fldl (%rsi); fld %st(0); faddp; fstpl 32(%rsi)", "fldl (%rsi); ffree %st(0); fincstp; fldl 8(%rsi); fstpl 32(%rsi)",
                 "fldl (%rsi); fldl 8(%rsi); fdecstp; fincstp; fstpl 32(%rsi); fstpl 40(%rsi)", "fnstcw 32(%rsi)", "fninit; fnstcw 32(%rsi)",
                 "movw $0x0f7f, 32(%rsi); fldcw 32(%rsi); fldl (%rsi); fistpl 40(%rsi); movw $0x37f, 32(%rsi); fldcw 32(%rsi)",
                 "movw $0x027f, 32(%rsi); fldcw 32(%rsi); fldl (%rsi); fdivl 8(%rsi); fstpl 40(%rsi); movw $0x37f, 32(%rsi); fldcw 32(%rsi)",
                 "fnclex; fnstsw 32(%rsi)", "fwait; fnop"):
        add(text, "xd")
    add("fldl 24(%rsi); subq $528, %rsp; andq $-16, %rsp; fxsave (%rsp); fstp %st(0); movdqa %xmm1, %xmm0; fxrstor (%rsp); fstpl 32(%rsi); leaq 128(%r15), %rsi; testl %eax, %eax",
        "xd")


def pairs():
    """What reads the flags after one instruction has written them and another has written them, or a part of them, once more: the
    translator picks its code for the reader by the writer it takes to be the last."""
    reads = {"o": OF, "no": OF, "b": CF, "ae": CF, "e": ZF, "ne": ZF, "be": CF | ZF, "a": CF | ZF, "s": SF, "ns": SF, "p": PF, "np": PF,
             "l": SF | OF, "ge": SF | OF, "le": ZF | SF | OF, "g": ZF | SF | OF}
    logic = ALL & ~AF
    first = [(x, ALL) for x in ("cmpq %rcx, %rdx", "cmpl %ecx, %edx", "cmpb %cl, %dl", "addl %ecx, %r9d", "subq %rdx, %r9", "incl %r9d",
                                "decq %r9", "negl %r9d", "comisd %xmm3, %xmm2", "ptest %xmm2, %xmm3", "cmpl %edx, %edx; stc")]
    first += [(x, logic) for x in ("testq %rdx, %rdx", "xorl %r9d, %r9d", "shrl $1, %r9d", "shlq $1, %r9", "andl $1, %r9d")]
    # (text, the flags it defines, the flags it leaves as they were)
    second = [(x, ALL, 0) for x in ("addq %rcx, %rax", "addb %cl, %al", "subl %ecx, %eax", "cmpw $5, %ax", "cmpl (%rsi), %eax", "negq %rax", "adcl %ecx, %eax",
                                    "sbbq %rcx, %rax", "popcntl %ecx, %eax", "lock; xaddl %eax, (%rsi)", "cmpxchgl %ecx, %ebx", "lock; cmpxchgq %rcx, (%rsi)",
                                    "comisd %xmm1, %xmm0", "ucomiss (%rsi), %xmm0", "ptest %xmm0, %xmm1", "pcmpistri $0, %xmm1, %xmm0")]
    second += [(x, logic, 0) for x in ("testb %cl, %al", "orq %rcx, %rax", "xorl %ecx, %eax", "shll $1, %eax", "lock; andl %ecx, (%rsi)")]
    second += [(x, logic & ~OF, 0) for x in ("shrq $9, %rax", "sarl $3, %eax", "shldl $7, %ecx, %eax")]
    second += [("incl %eax", ALL & ~CF, CF), ("decb %al", ALL & ~CF, CF), ("incq (%rsi)", ALL & ~CF, CF), ("roll $5, %eax", CF, ALL & ~CF & ~OF),
               ("imull %ecx, %eax", CF | OF, 0), ("mulq %rcx", CF | OF, 0), ("btl %ecx, %eax", CF, ZF), ("btsq $13, %rax", CF, ZF),
               ("bsfl %ecx, %eax", ZF, 0), ("stc", CF, ALL & ~CF), ("cmc", CF, ALL & ~CF), ("sahf", ALL & ~OF, OF),
               ("lock; cmpxchg16b (%rsi)", ZF, ALL & ~ZF), ("lock; cmpxchg8b (%rsi)", ZF, ALL & ~ZF),
               ("movq (%rsi), %rax; movq 8(%rsi), %rdx; lock; cmpxchg16b (%rsi)", ZF, ALL & ~ZF)]
    second += [(x, 0, ALL) for x in ("notl %eax", "leaq 3(%r9), %r9", "movq (%rsi), %rax", "bswapl %eax", "pushq %rcx; popq %r9", "movdqa %xmm1, %xmm3",
                                     "cvttss2si %xmm0, %eax", "crc32l %ecx, %eax", "movl $9, %ecx; rep; stosb")]
    forms = ("set{c} %r8b; movzbl %r8b, %r8d", "movl $1, %r8d; j{c} 1f; movl $2, %r8d; 1: nop", "movl $1, %r8d; movl $7, %r10d; cmov{c}l %r10d, %r8d")
    turn = 0
    for p, p_sets in first:
        for w, sets, keeps in second:
            good = sets | keeps & p_sets
            usable = [c for c, need in reads.items() if not need & ~good]
            start = f"movq %rax, %r9; {p}; {w}; "
            if not usable:
                continue
            add(start + "; ".join(f"set{c} %r8b; movb %r8b, {32 + i}(%rsi)" for i, c in enumerate(usable)), "i", good)
            written = [c for c in usable if reads[c] & sets and not reads[c] & ~sets]
            for form in forms:  # one condition alone, and nothing reads the flags after it
                turn += 1
                for c in dict.fromkeys(([written[turn % len(written)]] if written else []) + [usable[(turn * 5) % len(usable)]]):
                    add(start + form.format(c=c) + "; xorl %r9d, %r9d; movq %r8, 40(%rsi)", "i", logic)


def states():
    rnd = random.Random(20261229)
    out = []
    for n in range(SETS):
        s = bytearray(rnd.randbytes(STATE))
        if n == 1 or n >= 8:  # floats
            vals = [rnd.choice((1, -1)) * rnd.uniform(0.001, 5000) for _ in range(16 + 32)]
            if n == 9:
                vals = [rnd.choice((0.0, -0.0, math.inf, -math.inf, math.nan, 1.0, -2.5, 1e-40, 3e9, -3e9)) for _ in vals]
            f32 = struct.pack("<48f", *vals)
            s[0:64], s[128:256] = f32[:64], f32[64:]
        if n in (2, 3, 10):  # doubles
            vals = [rnd.choice((1, -1)) * rnd.uniform(0.01, 9e4) for _ in range(8 + 16)]
            if n == 3:
                vals = [rnd.choice((0.0, -0.0, math.inf, -math.inf, math.nan, 1.0, -2.5, 1e-310, 5e9, -1e19, 0.5, 1.5)) for _ in vals]
            f64 = struct.pack("<24d", *vals)
            s[0:64], s[128:256] = f64[:64], f64[64:]
        if n in (4, 5):  # doubles near one, for the functions of x87
            f64 = struct.pack("<24d", *[rnd.uniform(0.05, 0.95) if i != 9 else rnd.uniform(1, 6) for i in range(24)])
            s[0:64], s[128:256] = f64[:64], f64[64:]
        if n == 6:  # small whole numbers and zeros
            for i in range(0, STATE, 4):
                s[i:i + 4] = struct.pack("<i", rnd.choice((0, 1, -1, 2, 7, 255, 32767, -32768, 65535, 0x7FFFFFFF, -0x80000000)))
        if n == 7:
            s = bytearray(rnd.choice(b"\x00abcxyz AZ\xff\x80\x7f") for _ in range(STATE))
        # x87's 80-bit number at 32(%rsi): a proper one, whatever the rest
        s[160 + 7] |= 0x80
        s[160 + 8:160 + 10] = struct.pack("<H", 16383 + rnd.randint(-40, 40))
        s[96:104] = struct.pack("<Q", (rnd.getrandbits(16) & ALL) | 0x202)
        s[104:128] = bytes(24)
        out.append(bytes(s))
    return out


def assembly(mac: bool) -> str:
    u = "_" if mac else ""
    text = [".text", ".p2align 4"]
    for i, (code, *_rest) in enumerate(TESTS):
        code = code.replace("; ", "\n\t")
        text += [f"t{i}:", "\tpushq %rbp\n\tpushq %rbx\n\tpushq %r15\n\tpushq %r14\n\tmovq %rdi, %r15",
                 "\tmovups (%r15), %xmm0\n\tmovups 16(%r15), %xmm1\n\tmovups 32(%r15), %xmm2\n\tmovups 48(%r15), %xmm3",
                 "\tmovq 64(%r15), %rax\n\tmovq 72(%r15), %rcx\n\tmovq 80(%r15), %rdx\n\tmovq 88(%r15), %rbx",
                 "\tleaq 128(%r15), %rsi\n\tleaq 192(%r15), %rdi\n\tmovq %rsp, %r14\n\tpushq 96(%r15)\n\tpopfq", "\t" + code,
                 "\tmovq %r14, %rsp" if "fxsave" in code else "",
                 "\tpushfq\n\tpopq 96(%r15)\n\tcld", "\tmovups %xmm0, (%r15)\n\tmovups %xmm1, 16(%r15)\n\tmovups %xmm2, 32(%r15)\n\tmovups %xmm3, 48(%r15)",
                 "\tmovq %rax, 64(%r15)\n\tmovq %rcx, 72(%r15)\n\tmovq %rdx, 80(%r15)\n\tmovq %rbx, 88(%r15)",
                 "\tsubq %r15, %rsi\n\tsubq %r15, %rdi\n\tmovq %rsi, 104(%r15)\n\tmovq %rdi, 112(%r15)",
                 "\tpopq %r14\n\tpopq %r15\n\tpopq %rbx\n\tpopq %rbp\n\tret"]
    text += [".data" if not mac else ".section __DATA,__data", ".p2align 4", f".globl {u}all_tests", f"{u}all_tests:"]
    text += [f"\t.quad t{i}" for i in range(len(TESTS))]
    text += [f".globl {u}all_count", f"{u}all_count: .quad {len(TESTS)}", ".p2align 4", f".globl {u}all_states", f"{u}all_states:"]
    for s in states():
        text += ["\t.byte " + ",".join(map(str, s[i:i + 32])) for i in range(0, STATE, 32)]
    return "\n".join(text) + "\n"


DRIVER = """
long write(int, const void*, unsigned long);
int atoi(const char*);
extern void (*const all_tests[])(void*);
extern const long all_count;
extern const unsigned char all_states[];
int main(int argc, char** argv)
{
    static unsigned char state[%d] __attribute__((aligned(64)));
    for (long i = argc > 1 ? atoi(argv[1]) : 0; i < all_count; i++)
        for (int n = 0; n < %d; n++) {
            for (int k = 0; k < %d; k++) state[k] = all_states[n * %d + k];
            all_tests[i](state);
            unsigned char line[%d];
            *(int*)line = (int)i, *(int*)(line + 4) = n;
            for (int k = 0; k < %d; k++) line[8 + k] = state[k];
            write(1, line, sizeof line);
        }
    return 0;
}
""" % (STATE, SETS, STATE, STATE, STATE + 8, STATE)


def lanes(data, fmt):
    return struct.unpack(f"<{len(data) // struct.calcsize(fmt)}{fmt}", data)


def same_floats(a, b, fmt, slack, approx=False):
    for x, y, i in zip(lanes(a, fmt), lanes(b, fmt), range(99)):
        w = struct.calcsize(fmt)
        if a[i * w:i * w + w] == b[i * w:i * w + w] or (math.isnan(x) and math.isnan(y)):
            continue
        if approx and (x == 0 or math.isinf(x)) and not 1e-37 < abs(y) < 1e18 or approx and math.isinf(x) and math.isnan(y):
            continue  # a denormal number, which x86's approximations take for nought
        if not slack or math.isnan(x) or math.isnan(y) or math.isinf(x) or math.isinf(y):
            return False
        if abs(x - y) > slack * max(abs(x), abs(y), 1e-300):
            return False
    return True


def differs(kind, flags, want, got):
    """What is not the same, as text; empty: all is."""
    wrong = []
    fmt = "f" if "s" in kind or "a" in kind else "d"
    slack = 1.5 * 2 ** -11 if "a" in kind else 2.0 ** -20 if kind == "s~" else 2.0 ** -40 if "~" in kind else 0
    for r in range(4):
        a, b = want[r * 16:r * 16 + 16], got[r * 16:r * 16 + 16]
        if a != b and not (kind != "i" and "x" not in kind and same_floats(a, b, fmt, slack, "a" in kind)):
            wrong.append(f"xmm{r} {a.hex()} is {b.hex()}")
    for at, name in ((64, "rax"), (72, "rcx"), (80, "rdx"), (88, "rbx"), (104, "rsi"), (112, "rdi")):
        a, b = lanes(want[at:at + 8] + got[at:at + 8], "Q")
        if a != b:
            wrong.append(f"{name} {a:#x} is {b:#x}")
    a, b = (lanes(x[96:104], "Q")[0] & flags for x in (want, got))
    if a != b:
        wrong.append(f"flags {a:#x} are {b:#x}")
    a, b = want[128:], got[128:]
    if a != b and not ("x" in kind and same_floats(a, b, "d", slack)):
        first = next(i for i in range(128) if a[i] != b[i]) & ~7
        wrong.append(f"memory + {first}: {a[first:first + 16].hex()} is {b[first:first + 16].hex()}")
    return "; ".join(wrong)


def records(data):
    size = STATE + 8
    return {struct.unpack("<ii", data[i:i + 8]): data[i + 8:i + size] for i in range(0, len(data) - size + 1, size)}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("only", nargs="?", default="")
    ap.add_argument("--interp", action="store_true")
    args = ap.parse_args()
    instructions()
    pairs()
    if args.only:
        TESTS[:] = [t for t in TESTS if re.search(args.only, t[0])]
    out = pathlib.Path(os.environ.get("X86_TEST_OUT", str(HERE.parents[1] / "work" / "test_x86")))
    bench, folder = build_bench(out), out / "instructions"
    folder.mkdir(exist_ok=True)
    (folder / "driver.c").write_text(DRIVER, encoding="utf-8")
    objs = {}
    for target, mac in (("x86_64-apple-macos10.13", True), ("x86_64-unknown-linux-gnu", False)):
        tag = "mac" if mac else "pc"
        (folder / f"{tag}.s").write_text(assembly(mac), encoding="utf-8")
        for name in (f"{tag}.s", "driver.c"):
            obj = folder / f"{tag}_{name}.o"
            r = run([NDK / "clang.exe", f"--target={target}", "-O1", "-w", "-ffreestanding", "-fno-stack-protector", "-msse4.2", "-c", folder / name, "-o", obj])
            if r.returncode:
                sys.exit(r.stderr[:3000])
            objs.setdefault(tag, []).append(obj)
    ld = out / "programs" / "ld64.lld.exe"
    r = run([ld, "-arch", "x86_64", "-platform_version", "macos", "10.13", "10.13", "-undefined", "dynamic_lookup", "-no_fixup_chains",
             "-o", folder / "mac", *objs["mac"]])
    if r.returncode:
        sys.exit(r.stderr[:3000])
    line = f"cd {wsl(folder)} && gcc -no-pie -o ~/x86_instructions " + " ".join(o.name for o in objs["pc"]) + " && ~/x86_instructions > pc.out"
    if subprocess.run(["wsl", "-e", "bash", "-c", line]).returncode:
        sys.exit("FAILED: the PC's own run")
    want = records((folder / "pc.out").read_bytes())

    got, missing, start = {}, [], 0
    env = "OCERZ_JIT_CODE_MB=64" + (" OCERZ_INTERP_LO=1 OCERZ_INTERP_HI=0xffffffffffff" if args.interp else "")
    while start < len(TESTS):
        r = subprocess.run(["wsl", "-e", "bash", "-c", f"cd {wsl(folder)} && {env} timeout 200 {QEMU} {wsl(bench)} {wsl(folder / 'mac')} {start} > got.out 2> got.err"])
        new = records((folder / "got.out").read_bytes())
        got.update(new)
        if r.returncode == 0:
            break
        last = max(new, default=(start, -1))
        start = last[0] + 1 if last[1] == SETS - 1 else last[0]
        error = (folder / "got.err").read_text(encoding="utf-8", errors="replace")
        why = re.search(r"cannot go on|CRASH: [^,]*", error)
        missing.append((start, why.group(0) if why else f"exit {r.returncode}"))
        start += 1
        if len(missing) > 150:
            break
    bad = 0
    for i, why in missing:
        print(f"MISSING  {TESTS[i][0]}   ({why})")
    for i, (text, kind, flags, sets) in enumerate(TESTS):
        for n in range(SETS):
            if (i, n) not in got or (sets == "small" and n not in (4, 5)):
                continue
            wrong = differs(kind, flags, want[i, n], got[i, n])
            if wrong:
                bad += 1
                print(f"WRONG    {text}   (data {n}): {wrong}")
                break
    print(f"{len(TESTS)} instructions on {SETS} sets of data: {len(missing)} missing, {bad} wrong")
    print("all passed" if not bad and not missing else "failed")
    return 1 if bad or missing else 0


if __name__ == "__main__":
    sys.exit(main())
