#!/usr/bin/env python3
"""Two forms of Metal's shader converter that the translator treats in a cheaper way since 2026-12-25, by their results.

1. Constant-buffer reads behind a check of the buffer's length,
       select (icmp ugt i32 %bytes, 4K+3), ptr %cbuffer, ptr null
   are uniform reads now and go to the top of the function with their checks (air_const_hoist.cpp). The kernel here has such
   reads in the entry block, in a branch that depends on run-time data, in an inner loop, and through a second buffer whose
   address and length come out of a descriptor in constant memory. Lengths that let all, some or none of the reads through;
   a second buffer that is short, empty, nil, a wild address, an address below every buffer.
2. Checked writes,
       select (icmp ult i32 (shl %i, 2), %bytes), ptr (getelementptr i32, ptr %buffer, i64 (sext %i)), ptr inttoptr (i64 1024)
   keep the address's own guard and go to the write sink by its mask (AirLowering::checked_store_guard). The kernel writes
   through such selects in both orders of their values, and reads and writes through a third one, which must keep the old
   treatment. The buffer's address comes out of a descriptor: the results, nil, a wild address, an address below every buffer.

Each kernel is translated as now and with the change taken back (MLR_CORPUS_AB=16384 / 8192), run on Mesa's software driver
inside WSL (spv_exec.c), and both results must be what the kernel says here in Python. What lies around the buffers is not 0.

Needs gcc, libvulkan-dev and mesa-vulkan-drivers in WSL; without them the kernels are only translated and validated.

    python tests/test_shaders/checked_access_exec_test.py
"""
import os
import random
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "tools"))
import field_checks_exec_test as fields_test  # noqa: E402
import run_air_corpus as corpus  # noqa: E402
import toolchain  # noqa: E402
from local_ptr_phi_contract_test import PRELUDE, wrap_bitcode  # noqa: E402

M32 = 0xFFFFFFFF
BASE = 0x1000000000
AT = [0x1030, 0x5050, 0x9010, 0x20000, 0xD0F0]  # spv_exec.c: buffers 0 (cbuffer), 1 (asked), 2 (descriptor), 3 (results), 4 (second)
RESULTS = 1024  # words of buffer 3
NO_HOIST, FULL_STORE = 16384, 8192  # metal_shaders.hpp kTranslatorAbNoCheckedHoist, kTranslatorAbFullStoreTest
FRESH = 0xABABABAB  # what spv_exec.c fills the results with

ENTRY = [3, 40, 301, 1000]       # words read in the entry block
YES = [7, 300, 2000]             # words read where the number asked for is odd
NO = [5, 64, 513]                # ... is even
LOOP = [9, 129]                  # words read in every turn of an inner loop
SECOND = [2, 77, 900]            # words of the second buffer, in the "yes" branch
TURNS = 12

ARGS = """!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"cb"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"asked"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"desc"}
!6 = !{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
"""


def read(tag: str, buf: str, length: str, k: int) -> str:
    return f"""  %{tag}c = icmp ugt i32 {length}, {4 * k + 3}
  %{tag}p = select i1 %{tag}c, ptr addrspace(2) {buf}, ptr addrspace(2) null
  %{tag}g = getelementptr i32, ptr addrspace(2) %{tag}p, i64 {k}
  %{tag}v = load i32, ptr addrspace(2) %{tag}g, align 4
"""


def reader() -> str:
    t = PRELUDE + """
define void @k(ptr addrspace(2) %cb, ptr addrspace(2) %asked, ptr addrspace(2) %desc, ptr addrspace(1) %out) {
entry:
  %bytes = load i32, ptr addrspace(2) %asked, align 4
  %cp = getelementptr inbounds i32, ptr addrspace(2) %asked, i64 1
  %count = load i32, ptr addrspace(2) %cp, align 4
"""
    acc = "0"
    for j, k in enumerate(ENTRY):
        t += read(f"e{j}", "%cb", "%bytes", k)
        t += f"  %es{j} = add i32 {acc}, %e{j}v\n"
        acc = f"%es{j}"
    t += f"  store i32 {acc}, ptr addrspace(1) %out, align 4\n  br label %loop\n"
    t += """loop:
  %l = phi i32 [ 0, %entry ], [ %l2, %next ]
  %l6 = zext i32 %l to i64
  %ln = add i64 %l6, 2
  %np = getelementptr inbounds i32, ptr addrspace(2) %asked, i64 %ln
  %n = load i32, ptr addrspace(2) %np, align 4
  %bit = and i32 %n, 1
  %odd = icmp ne i32 %bit, 0
  br i1 %odd, label %yes, label %no
yes:
"""
    acc = "%n"
    for j, k in enumerate(YES):
        t += read(f"y{j}", "%cb", "%bytes", k)
        t += f"  %ys{j} = xor i32 {acc}, %y{j}v\n"
        acc = f"%ys{j}"
    # The second buffer: its address and its length come out of a descriptor in constant memory.
    t += """  %sa = load ptr addrspace(2), ptr addrspace(2) %desc, align 8
  %sle = getelementptr inbounds i8, ptr addrspace(2) %desc, i64 16
  %sl64 = load i64, ptr addrspace(2) %sle, align 8
  %sl = trunc i64 %sl64 to i32
"""
    for j, k in enumerate(SECOND):
        t += read(f"s{j}", "%sa", "%sl", k)
        t += f"  %ss{j} = add i32 {acc}, %s{j}v\n"
        acc = f"%ss{j}"
    t += f"  br label %inner\ninner:\n  %i = phi i32 [ 0, %yes ], [ %i2, %inner ]\n  %ia = phi i32 [ {acc}, %yes ], [ %ia2, %inner ]\n"
    acc = "%ia"
    for j, k in enumerate(LOOP):
        t += read(f"l{j}", "%cb", "%bytes", k)
        t += f"  %lm{j} = mul i32 {acc}, 31\n  %ls{j} = add i32 %lm{j}, %l{j}v\n"
        acc = f"%ls{j}"
    t += f"  %ia2 = add i32 {acc}, %i\n  %i2 = add i32 %i, 1\n  %again = icmp ult i32 %i2, 3\n  br i1 %again, label %inner, label %next\nno:\n"
    acc = "%n"
    for j, k in enumerate(NO):
        t += read(f"n{j}", "%cb", "%bytes", k)
        t += f"  %ns{j} = sub i32 {acc}, %n{j}v\n"
        acc = f"%ns{j}"
    return t + f"""  br label %next
next:
  %v = phi i32 [ %ia2, %inner ], [ {acc}, %no ]
  %oa = add i64 %l6, 1
  %op = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %oa
  store i32 %v, ptr addrspace(1) %op, align 4
  %l2 = add i32 %l, 1
  %go = icmp ult i32 %l2, %count
  br i1 %go, label %loop, label %end
end:
  ret void
}}
!air.kernel = !{{!0}}
!0 = !{{ptr @k, !1, !2}}
""" + ARGS


def read_model(mem: bytes, length: int, numbers: list, second_at, second_len: int) -> list:
    def rd(buf_off, blen, k):  # buf_off None = no buffer there
        if blen <= 4 * k + 3 or buf_off is None:
            return 0
        return struct.unpack_from("<I", mem, buf_off + 4 * k)[0]
    acc = 0
    for k in ENTRY:
        acc = acc + rd(AT[0], length, k) & M32
    out = [acc]
    for n in numbers:
        a = n
        if n & 1:
            for k in YES:
                a ^= rd(AT[0], length, k)
            for k in SECOND:
                a = a + rd(second_at, second_len, k) & M32
            for i in range(3):
                for k in LOOP:
                    a = a * 31 + rd(AT[0], length, k) & M32
                a = a + i & M32
        else:
            for k in NO:
                a = a - rd(AT[0], length, k) & M32
        out.append(a)
    return out


def writer() -> str:
    """For each number n asked for: a word to n, one to n + 1 (the select's values the other way round), and 1 added to n + 2."""
    nowhere = "ptr addrspace(1) inttoptr (i64 1024 to ptr addrspace(1))"
    return PRELUDE + f"""
define void @k(ptr addrspace(2) %cb, ptr addrspace(2) %asked, ptr addrspace(2) %desc, ptr addrspace(1) %out) {{
entry:
  %bytes = load i32, ptr addrspace(2) %asked, align 4
  %cp = getelementptr inbounds i32, ptr addrspace(2) %asked, i64 1
  %count = load i32, ptr addrspace(2) %cp, align 4
  %to = load ptr addrspace(1), ptr addrspace(2) %desc, align 8
  br label %loop
loop:
  %l = phi i32 [ 0, %entry ], [ %l2, %loop ]
  %l6 = zext i32 %l to i64
  %ln = add i64 %l6, 2
  %np = getelementptr inbounds i32, ptr addrspace(2) %asked, i64 %ln
  %n = load i32, ptr addrspace(2) %np, align 4
  %s = shl i32 %l, 8
  %b0 = shl i32 %n, 2
  %c0 = icmp ult i32 %b0, %bytes
  %x0 = sext i32 %n to i64
  %a0 = getelementptr i32, ptr addrspace(1) %to, i64 %x0
  %q0 = select i1 %c0, ptr addrspace(1) %a0, {nowhere}
  %v0 = or i32 %s, 90
  store i32 %v0, ptr addrspace(1) %q0, align 4
  %n1 = add i32 %n, 1
  %b1 = shl i32 %n1, 2
  %c1 = icmp uge i32 %b1, %bytes
  %x1 = sext i32 %n1 to i64
  %a1 = getelementptr i32, ptr addrspace(1) %to, i64 %x1
  %q1 = select i1 %c1, {nowhere}, ptr addrspace(1) %a1
  %v1 = or i32 %s, 165
  store i32 %v1, ptr addrspace(1) %q1, align 4
  %n2 = add i32 %n, 2
  %b2 = shl i32 %n2, 2
  %c2 = icmp ult i32 %b2, %bytes
  %x2 = sext i32 %n2 to i64
  %a2 = getelementptr i32, ptr addrspace(1) %to, i64 %x2
  %q2 = select i1 %c2, ptr addrspace(1) %a2, {nowhere}
  %was = load i32, ptr addrspace(1) %q2, align 4
  %v2 = add i32 %was, 1
  store i32 %v2, ptr addrspace(1) %q2, align 4
  %l2 = add i32 %l, 1
  %go = icmp ult i32 %l2, %count
  br i1 %go, label %loop, label %end
end:
  ret void
}}
!air.kernel = !{{!0}}
!0 = !{{ptr @k, !1, !2}}
""" + ARGS


def write_model(length: int, numbers: list, there: bool) -> list:
    w = [FRESH] * RESULTS
    if not there:
        return w
    for place, n in enumerate(numbers):
        for step, value in ((0, place << 8 | 90), (1, place << 8 | 165), (2, None)):
            at = n + step & M32
            if (at << 2 & M32) < length:
                w[at] = value if value is not None else w[at] + 1 & M32
    return w


def loads_ahead(spv: bytes) -> int:
    """Memory reads of the function's first block."""
    w = struct.unpack(f"<{len(spv) // 4}I", spv)
    i, n, inside = 5, 0, False
    while i < len(w):
        op = w[i] & 0xFFFF
        if op == 248 and not inside:  # OpLabel of the first block
            inside = True
        elif inside and op in (249, 250, 251, 253, 254):  # a branch, a switch, a return
            break
        elif inside and op == 61:  # OpLoad
            n += 1
        i += w[i] >> 16
    return n


def main() -> int:
    tc = toolchain.find()
    llvm_as, val = tc.ndk_tool("llvm-as"), corpus.find_spirv_val()
    work = corpus.WORK / "checked_access"
    in_dir = work / "in"
    in_dir.mkdir(parents=True, exist_ok=True)
    for old in in_dir.glob("*"):
        old.unlink()
    kernels = {"reader": (reader(), NO_HOIST), "writer": (writer(), FULL_STORE)}
    for name, (text, _) in kernels.items():
        ll, bc = work / f"{name}.ll", work / f"{name}.bc"
        ll.write_text(text, encoding="utf-8")
        subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
        (in_dir / f"0000_cs_{name}_cs_abcdef0123456789.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))
    bad, spv = 0, {}
    exe = corpus.build()
    for way, mask in (("now", 0), ("before", NO_HOIST | FULL_STORE), ("other", None)):
        out = work / way
        out.mkdir(exist_ok=True)
        for name, (_, bit) in kernels.items():
            # "other": the switch of the other kernel's change, which must leave this one as it is.
            ab = mask if mask is not None else (NO_HOIST | FULL_STORE) & ~bit
            res = subprocess.run([str(exe), str(in_dir), str(out), name], capture_output=True, text=True,
                                 env={**os.environ, "MLR_CORPUS_AB": str(ab)})
            p = out / f"0000_cs_{name}_cs_abcdef0123456789.spv"
            if f"{p.stem}.air.bc\tcs\tok" not in res.stdout:
                print(f"{name}, {way}: not translated: {res.stdout.strip()[:300]} {res.stderr.strip()[:300]}")
                return 1
            if val:
                chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(p)], capture_output=True, text=True)
                if chk.returncode:
                    print(f"{name}, {way}: invalid SPIR-V: {(chk.stderr or chk.stdout).strip()}")
                    bad += 1
            spv[name, way] = p
    for name in kernels:
        now, before, other = (spv[name, w].read_bytes() for w in ("now", "before", "other"))
        if now == before:
            print(f"{name}: taking the change back changes nothing")
            bad += 1
        if now != other:
            print(f"{name}: the other change's switch changes it")
            bad += 1
    ahead = [loads_ahead(spv["reader", w].read_bytes()) for w in ("now", "before")]
    if ahead[0] < ahead[1] + len(YES) + len(NO) + len(LOOP):
        print(f"reader: {ahead[0]} memory reads in the first block, {ahead[1]} before the change: the checked reads are not there")
        bad += 1

    if not shutil.which("wsl"):
        print("no WSL here: translated and validated only")
        return 1 if bad else 0
    run = f"/tmp/machlator_spv_exec_checked_{zlib.crc32(str(HERE).encode()):08x}"  # one per tree
    r = fields_test.wsl(f"cc -O1 -DRESULT_WORDS={RESULTS} -o {run} '{fields_test.posix(HERE)}/spv_exec.c' -lvulkan")
    if r.returncode:
        print("no compiler with Vulkan in WSL: translated and validated only\n" + r.stderr[:300])
        return 1 if bad else 0
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
    rnd, checked = random.Random(11), 0
    address = {None: 0, "wild": 0x7FC0000012345678, "low": 0x4000}

    def run_case(kernel: str, cname: str, memory: bytearray, want: list, whole: bool) -> None:
        nonlocal bad, checked
        image = work / f"{kernel}_{cname}.mem"
        image.write_bytes(memory)
        got = {}
        for way in ("now", "before"):
            r = fields_test.wsl(f"{icd} {run} '{fields_test.posix(spv[kernel, way])}' base '{fields_test.posix(image)}'")
            if r.returncode:
                print(f"{kernel} {cname}, {way}: failed ({r.returncode}) {r.stderr[:300]}")
                bad += 1
                continue
            have = [int(line.split()[1], 16) for line in r.stdout.splitlines()]
            got[way] = have
            checked += len(want)
            wrong = [i for i, (w, h) in enumerate(zip(want, have)) if w != h]
            if wrong or len(have) < len(want):
                bad += 1
                print(f"{kernel} {cname}, {way}: {len(wrong)} of {len(want)} results differ, first at {wrong[0] if wrong else len(have)}: "
                      f"{have[wrong[0]]:08x}, not {want[wrong[0]]:08x}" if wrong else f"{kernel} {cname}, {way}: {len(have)} results")
            if not whole and any(v != FRESH for v in have[len(want):]):
                bad += 1
                print(f"{kernel} {cname}, {way}: written past the results")
        if len(got) == 2 and got["now"] != got["before"]:
            bad += 1
            print(f"{kernel} {cname}: the results of the two translations differ")

    def fresh() -> bytearray:
        return bytearray(struct.pack("<131072I", *(rnd.randrange(1, 1 << 32) for _ in range(131072))))

    # 1. Reads. (name, the cbuffer's length in bytes, the second buffer: where or what, its length)
    cases = [(f"len{length}", length, AT[4], 4000) for length in (0, 3, 16, 31, 164, 1207, 1208, 2052, 4004, 8004, 1 << 20)]
    cases += [("second_short", 8004, AT[4], 311), ("second_empty", 8004, AT[4], 0), ("second_nil", 8004, None, 4000),
              ("second_wild", 8004, "wild", 4000), ("second_low", 8004, "low", 4000)]
    for cname, length, second, second_len in cases:
        memory = fresh()
        numbers = [rnd.randrange(0, 1 << 32) for _ in range(TURNS)]
        struct.pack_into(f"<{2 + TURNS}I", memory, AT[1], length, TURNS, *numbers)
        struct.pack_into("<QQQ", memory, AT[2], BASE + second if isinstance(second, int) else address[second], 0, second_len)
        want = read_model(bytes(memory), length, numbers, second if isinstance(second, int) else None, second_len)
        run_case("reader", cname, memory, want, False)
    # 2. Writes. Numbers whose three words are in the buffer, at its end, behind it, and below it; none of them is one that
    # the check lets through and the address takes 4 GiB away (2^30 and its multiples), which a Mac would not survive either.
    places = [0, 1, 5, 297, 298, 299, 300, 301, 302, 1000, 100000, M32, M32 - 1, M32 - 2, 1 << 29, 0x12345678]
    for cname, length, to in (("there", 4 * 300 + 2, AT[3]), ("none", 0, AT[3]), ("small", 9, AT[3]), ("nil", 4 * 300, None),
                              ("wild", 4 * 300, "wild"), ("low", 4 * 300, "low")):
        memory = fresh()
        struct.pack_into(f"<{2 + len(places)}I", memory, AT[1], length, len(places), *places)
        struct.pack_into("<Q", memory, AT[2], BASE + to if isinstance(to, int) else address[to])
        run_case("writer", cname, memory, write_model(length, places, isinstance(to, int)), True)
    print(f"checked reads and writes: {checked} results compared with what the kernels say: " + ("FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
