#!/usr/bin/env python3
"""One bounds check for all fields a shader reads of a buffer's element (air_field_checks.hpp), by its results.

A kernel written here reads elements the way Metal's shader converter does: each field behind its own comparison with the
buffer's length and its own `select ptr, null`. It is translated twice, with one check an element and with every field's own
(MLR_CORPUS_AB=512, the launcher's MACHLATOR_FIELD_CHECKS=0), and run on Mesa's software driver inside WSL (spv_exec.c). The
elements asked for: inside, the last one, the first one behind the end, number -1, numbers whose product with the element's
size wraps round to the buffer's start, and one that the buffer's end cuts. What lies around the buffer is not 0, so a read
that gets out of it shows. A second kernel writes the fields.

Also: how many checks are left (OpULessThan), and that words whose element is not known keep checks of their own.

Float fields are read through a pointer cast of the checked address (`bitcast i32* to float*`). Such a word is still a word read
beside its check: of a word or two the buffer's address stays and the value is made 0 (MLR_CORPUS_AB=4096 takes that back, the
third translation here). A checked address that goes through a phi, or that is written through its cast, is not: the kernels
`through_phi` and `cast_written` say by their results that those keep the selected address.

Needs gcc, libvulkan-dev and mesa-vulkan-drivers in WSL; without them the kernels are only translated and validated.

    python tests/test_shaders/field_checks_exec_test.py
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
import run_air_corpus as corpus  # noqa: E402
import toolchain  # noqa: E402
from local_ptr_phi_contract_test import PRELUDE, wrap_bitcode  # noqa: E402

M32 = 0xFFFFFFFF
AT_ITEMS, AT_ASKED, AT_OUT = 0x1030, 0x5050, 0x20000  # spv_exec.c: buffers 0, 1 and 3
RESULTS = 1024  # words of buffer 3
STRIDE = 55  # words of an element, not a power of two: products wrap to any number
ITEMS = 9
CUT = 20  # words of a tenth element that are there

# (name, what an element's first word number is made of, the fields' word numbers, as `idx = ...` lines with K = the word)
WORDS = ("  %{t}b = mul i32 %n, 55\n", "  %{t}i = add i32 %{t}b, {k}\n")
BYTES = ("  %{t}s = shl i32 %n, 6\n  %{t}b = and i32 %{t}s, 1048512\n",  # elements of 16 words, offsets in bytes
         "  %{t}o = {op} i32 %{t}b, {b}\n  %{t}i = lshr exact i32 %{t}o, 2\n")
LIST = ("  %{t}b = add i32 %n, 0\n", "  %{t}i = add i32 %{t}b, {k}\n")  # words one behind the other: no element is known


def kernel(form: tuple[str, str], fields: list[int], again: bool, space: int, behind: bool = True, cast: bool = False) -> str:
    """For each number asked for: each field, and (`behind`) the word behind the first one, which has no check of its own.

    Without that word the pointers of a check are only read through at the number that was checked: of a word or two the buffer's
    address then stays as it is, and the result is made 0. `cast`: the fields are floats, read through a cast of the address."""
    base, index = form
    word, at = ("float", "f") if cast else ("i32", "a")
    per = len(fields) + behind
    body = base.replace("{t}", "")
    for j, k in enumerate(fields):
        t = f"f{j}"
        if again:  # the converter computes the element's place anew for each field
            body += base.replace("{t}", t)
        line = index.replace("{k}", str(k)).replace("{b}", str(4 * k)).replace("{op}", "or" if j % 2 and k < 16 else "add")
        body += line.replace("%{t}b", f"%{t}b" if again else "%b").replace("{t}", t)
        body += f"""  %{t}w = lshr i32 %bytes, 2
  %{t}c = icmp ult i32 %{t}i, %{t}w
  %{t}p = select i1 %{t}c, ptr addrspace({space}) %items, ptr addrspace({space}) null
  %{t}x = sext i32 %{t}i to i64
  %{t}a = getelementptr i32, ptr addrspace({space}) %{t}p, i64 %{t}x
  %{t}f = bitcast ptr addrspace({space}) %{t}a to ptr addrspace({space})
  %{t}v = load {word}, ptr addrspace({space}) %{t}{at}, align 4
  %{t}q = add i64 %at, {j}
  %{t}r = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %{t}q
  store {word} %{t}v, ptr addrspace(1) %{t}r, align 4
"""
        if not cast:
            body = body.replace(f"  %{t}f = bitcast ptr addrspace({space}) %{t}a to ptr addrspace({space})\n", "")
        if j == 0 and behind:
            body += f"""  %na = getelementptr inbounds i32, ptr addrspace({space}) %{t}a, i64 1
  %nv = load i32, ptr addrspace({space}) %na, align 4
  %nq = add i64 %at, {len(fields)}
  %nr = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %nq
  store i32 %nv, ptr addrspace(1) %nr, align 4
"""
        if j == len(fields) // 2:  # the element's other fields in another block
            body += "  %odd = icmp eq i32 %n, 123456\n  br i1 %odd, label %next, label %more\nmore:\n"
    return PRELUDE + f"""
define void @k(ptr addrspace({space}) %items, ptr addrspace(2) %asked, ptr addrspace(1) %out) {{
entry:
  %bytes = load i32, ptr addrspace(2) %asked, align 4
  %cp = getelementptr inbounds i32, ptr addrspace(2) %asked, i64 1
  %count = load i32, ptr addrspace(2) %cp, align 4
  br label %loop
loop:
  %l = phi i32 [ 0, %entry ], [ %l2, %next ]
  %l6 = zext i32 %l to i64
  %ln = add i64 %l6, 2
  %np = getelementptr inbounds i32, ptr addrspace(2) %asked, i64 %ln
  %n = load i32, ptr addrspace(2) %np, align 4
  %at = mul i64 %l6, {per}
{body}  br label %next
next:
  %l2 = add i32 %l, 1
  %go = icmp ult i32 %l2, %count
  br i1 %go, label %loop, label %end
end:
  ret void
}}
!air.kernel = !{{!0}}
!0 = !{{ptr @k, !1, !2}}
!1 = !{{}}
!2 = !{{!3, !4, !5}}
!3 = !{{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 {space}, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"items"}}
!4 = !{{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"asked"}}
!5 = !{{i32 2, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}}
"""


def writer(fields: list[int], cast: bool = False) -> str:
    """For each number asked for: 256 * its place in the list + the field's word, into each field of that element of buffer 3.

    `cast`: through a pointer cast of the checked address."""
    body = "  %b = mul i32 %n, 55\n  %w = lshr i32 %bytes, 2\n  %v = shl i32 %l, 8\n"
    for j, k in enumerate(fields):
        body += f"""  %i{j} = add i32 %b, {k}
  %c{j} = icmp ult i32 %i{j}, %w
  %p{j} = select i1 %c{j}, ptr addrspace(1) %out, ptr addrspace(1) null
  %x{j} = sext i32 %i{j} to i64
  %a{j} = getelementptr i32, ptr addrspace(1) %p{j}, i64 %x{j}
  %v{j} = add i32 %v, {k}
"""
        if cast:
            body += f"  %f{j} = bitcast ptr addrspace(1) %a{j} to ptr addrspace(1)\n  store i32 %v{j}, ptr addrspace(1) %f{j}, align 4\n"
        else:
            body += f"  store i32 %v{j}, ptr addrspace(1) %a{j}, align 4\n"
    text = kernel(WORDS, [0], False, 1)
    start = text.index("  %at = mul i64")
    return text[:start] + body + text[text.index("  br label %next\nnext:"):]


PHI_FIELDS = [3, 9]  # the odd places of the list read the first one, the even places the second


def through_phi() -> str:
    """Two checked words of an element; which one is read is decided behind them, so the read takes its address from a phi."""
    body = "  %b = mul i32 %n, 55\n  %w = lshr i32 %bytes, 2\n"
    for j, k in enumerate(PHI_FIELDS):
        body += f"""  %i{j} = add i32 %b, {k}
  %c{j} = icmp ult i32 %i{j}, %w
  %p{j} = select i1 %c{j}, ptr addrspace(1) %items, ptr addrspace(1) null
  %x{j} = sext i32 %i{j} to i64
  %a{j} = getelementptr i32, ptr addrspace(1) %p{j}, i64 %x{j}
"""
    body += """  %bit = and i32 %l, 1
  %first = icmp ne i32 %bit, 0
  br i1 %first, label %one, label %two
one:
  br label %both
two:
  br label %both
both:
  %a = phi ptr addrspace(1) [ %a0, %one ], [ %a1, %two ]
  %v = load i32, ptr addrspace(1) %a, align 4
  %r = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %l6
  store i32 %v, ptr addrspace(1) %r, align 4
"""
    text = kernel(WORDS, [0], False, 1)
    start = text.index("  %at = mul i64")
    return text[:start] + body + text[text.index("  br label %next\nnext:"):]


def wsl(command: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=80)


def posix(path: Path) -> str:
    return "/mnt/" + path.drive[0].lower() + path.as_posix()[2:]


def comparisons(spv: bytes) -> int:
    w = struct.unpack(f"<{len(spv) // 4}I", spv)
    i, n = 5, 0
    while i < len(w):
        n += (w[i] & 0xFFFF) == 176  # OpULessThan
        i += w[i] >> 16
    return n


def main() -> int:
    tc = toolchain.find()
    llvm_as, val = tc.ndk_tool("llvm-as"), corpus.find_spirv_val()
    work = corpus.WORK / "field_checks"
    in_dir = work / "in"
    in_dir.mkdir(parents=True, exist_ok=True)

    unwrap = pow(STRIDE, -1, 1 << 32)  # n with n * STRIDE == 1 modulo 2^32
    rare = [0, 3, ITEMS - 1, ITEMS, ITEMS + 1, M32, -7 * unwrap & M32, -40 * unwrap & M32, 2 * unwrap & M32, 1 << 31, 77777]
    words = STRIDE * ITEMS + CUT
    fields = [0, 2, 4, 11, 14, 27, 28, 29, 48, 54]
    cases = {  # name: (kernel, words of an element (0 = not known), the element's first word, fields, numbers, words there)
        "words": (kernel(WORDS, fields, False, 1), STRIDE, lambda n: n * STRIDE & M32, fields, rare, words),
        "words_again": (kernel(WORDS, fields, True, 2), STRIDE, lambda n: n * STRIDE & M32, fields, rare, words),
        "late_fields": (kernel(WORDS, fields[3:], False, 1), STRIDE, lambda n: n * STRIDE & M32, fields[3:], rare, words),
        "next_element": (kernel(WORDS, [0, 7, 55, 60, 109], False, 1), STRIDE, lambda n: n * STRIDE & M32, [0, 7, 55, 60, 109], rare, words),
        "bytes": (kernel(BYTES, [0, 5, 8, 15, 16, 21], False, 1), 16, lambda n: (n << 6 & 1048512) >> 2, [0, 5, 8, 15, 16, 21],
                  [0, 1, 30, 31, 32, 33, 16383, M32, 1 << 20, 1 << 26], 16 * 32 + 7),
        "bytes_again": (kernel(BYTES, [4, 6, 7, 12], True, 2), 16, lambda n: (n << 6 & 1048512) >> 2, [4, 6, 7, 12],
                        [0, 1, 30, 31, 32, 33, 16383, M32], 16 * 32),
        "list": (kernel(LIST, [0, 1, 2, 3], False, 1), 0, lambda n: n, [0, 1, 2, 3], [0, 5, words - 4, words - 2, words, M32, M32 - 1, 1 << 30], words),
    }
    few = [0, 4, 5, words - 2, words - 1, words, M32, M32 - 1, 1 << 30, 1 << 31]
    cases |= {  # read beside the check, nothing else: `behind` False
        "one_field": (kernel(WORDS, [3], False, 1, False), STRIDE, lambda n: n * STRIDE & M32, [3], rare, words),
        "two_fields": (kernel(WORDS, [2, 9], False, 2, False), STRIDE, lambda n: n * STRIDE & M32, [2, 9], rare, words),
        "far_fields": (kernel(WORDS, [2, 40], True, 1, False), STRIDE, lambda n: n * STRIDE & M32, [2, 40], rare, words),
        "one_word": (kernel(LIST, [0], False, 1, False), 0, lambda n: n, [0], few, words),
        "two_words": (kernel(LIST, [0, 1], False, 2, False), 0, lambda n: n, [0, 1], few, words),
        "one_of_bytes": (kernel(BYTES, [6], False, 1, False), 16, lambda n: (n << 6 & 1048512) >> 2, [6], [0, 1, 31, 32, 33, 16383, M32, 1 << 26], 16 * 32 + 6),
        "no_buffer": (kernel(WORDS, [0, 1], False, 1, False), STRIDE, lambda n: n * STRIDE & M32, [0, 1], rare, 0),
    }
    cases |= {  # floats, read through a cast of the checked address
        "one_float": (kernel(WORDS, [3], False, 1, False, True), STRIDE, lambda n: n * STRIDE & M32, [3], rare, words),
        "two_floats": (kernel(WORDS, [2, 9], False, 2, False, True), STRIDE, lambda n: n * STRIDE & M32, [2, 9], rare, words),
        "float_word": (kernel(LIST, [0], False, 1, False, True), 0, lambda n: n, [0], few, words),
        "floats": (kernel(WORDS, fields, False, 1, False, True), STRIDE, lambda n: n * STRIDE & M32, fields, rare, words),
    }
    floats = {"one_float", "two_floats", "float_word", "floats"}
    cheap = {"one_float", "two_floats", "float_word"}  # a word or two: the address stays, the value is made 0
    lone = {"one_field", "two_fields", "far_fields", "one_word", "two_words", "one_of_bytes", "no_buffer"} | floats
    written = [0, 2, 11, 12, 54]
    asked = [0, 3, 17, 18, 19, M32, -7 * unwrap & M32, 77777]  # the 18th is cut: 10 words of it are there
    cases["written"] = (writer(written), STRIDE, None, written, asked, 18 * STRIDE + 10)
    cases["cast_written"] = (writer(written, True), STRIDE, None, written, asked, 18 * STRIDE + 10)
    cases["through_phi"] = (through_phi(), STRIDE, lambda n: n * STRIDE & M32, PHI_FIELDS, rare, words)
    writers = {"written", "cast_written"}
    for old in in_dir.glob("*"):
        old.unlink()
    for name, case in cases.items():
        ll, bc = work / f"{name}.ll", work / f"{name}.bc"
        ll.write_text(case[0], encoding="utf-8")
        subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
        (in_dir / f"0000_cs_{name}_cs_abcdef0123456789.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))
    bad, spv = 0, {}
    exe = corpus.build()
    for way, env in (("shared", {}), ("own", {"MLR_CORPUS_AB": "512"}), ("stopped", {"MLR_CORPUS_AB": "4096"})):
        out = work / way
        out.mkdir(exist_ok=True)
        res = subprocess.run([str(exe), str(in_dir), str(out)], capture_output=True, text=True, env={**os.environ, **env})
        for name in cases:
            p = out / f"0000_cs_{name}_cs_abcdef0123456789.spv"
            if f"{p.stem}.air.bc\tcs\tok" not in res.stdout:
                print(f"{name}, {way}: not translated: {res.stdout.strip()[:300]}")
                return 1
            if val:
                chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(p)], capture_output=True, text=True)
                if chk.returncode:
                    print(f"{name}, {way}: invalid SPIR-V: {(chk.stderr or chk.stdout).strip()}")
                    bad += 1
            spv[name, way] = p
    for name, (_, element, _, fs, _, _) in cases.items():
        shared, own = (comparisons(spv[name, w].read_bytes()) for w in ("shared", "own"))
        # Each element gets one check a block instead of one a field; the shader's own comparisons stay in the module, unused.
        blocks = 1 if name in writers or name == "through_phi" else len({(k // element if element else k, j > len(fs) // 2) for j, k in enumerate(fs)})
        if shared - own != blocks:
            print(f"{name}: {shared - own} shared checks, not {blocks}")
            bad += 1
        # A cast between the address and the read changes the translation only where the cheap form is taken.
        if (spv[name, "shared"].read_bytes() != spv[name, "stopped"].read_bytes()) != (name in cheap):
            print(f"{name}: the form with the address kept is {'not taken' if name in cheap else 'taken'} through a pointer cast")
            bad += 1

    if not shutil.which("wsl"):
        print("no WSL here: translated and validated only")
        return 1 if bad else 0
    run = f"/tmp/machlator_spv_exec_fields_{zlib.crc32(str(HERE).encode()):08x}"  # one per tree
    r = wsl(f"cc -O1 -DRESULT_WORDS={RESULTS} -o {run} '{posix(HERE)}/spv_exec.c' -lvulkan")
    if r.returncode:
        print("no compiler with Vulkan in WSL: translated and validated only\n" + r.stderr[:300])
        return 1 if bad else 0
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
    rnd, checked, cut = random.Random(5), 0, 0
    for name, (_, element, start, fs, numbers, there) in cases.items():
        writes = name in writers
        # Floats: no word is not-a-number, so that a driver has no reason to change one on its way.
        keep = ~(1 << 23) & M32 if name in floats else M32
        memory = bytearray(struct.pack("<131072I", *(rnd.randrange(1, 1 << 32) & keep for _ in range(131072))))
        data = struct.unpack_from(f"<{there + 4}I", memory, AT_ITEMS)
        struct.pack_into(f"<{2 + len(numbers)}I", memory, AT_ASKED, 4 * there + 2, len(numbers), *numbers)  # 2: bytes of no whole word
        image = work / f"{name}.mem"
        image.write_bytes(memory)
        for way in ("shared", "own", "stopped"):
            r = wsl(f"{icd} {run} '{posix(spv[name, way])}' base '{posix(image)}'")
            if r.returncode:
                print(f"{name}, {way}: failed ({r.returncode}) {r.stderr[:300]}")
                bad += 1
                continue
            got = [int(line.split()[1], 16) for line in r.stdout.splitlines()]
            if writes:
                want = [0xABABABAB] * len(got)
                for i, n in enumerate(numbers):
                    at = [n * STRIDE + k & M32 for k in fs]
                    for k, a in zip(fs, at):
                        if a < there and (way == "own" or all(b < there for b in at)):
                            want[a] = 256 * i + k
                checked += len(want)
                wrong = [f"word {a}: {h:08x}, not {w:08x}" for a, (w, h) in enumerate(zip(want, got)) if w != h]
                bad += len(wrong)
                print("\n".join(f"{name}, {way}: {w}" for w in wrong[:6]), end="\n" if wrong else "")
                continue
            per = 1 if name == "through_phi" else len(fs) + (name not in lone)
            for i, n in enumerate(numbers):
                at = [start(n) + k & M32 for k in fs]
                want = []
                for k, a in zip(fs, at):
                    group = [b for j, b in zip(fs, at) if element and j // element == k // element]
                    whole = all(b < there for b in group or [a])
                    want.append(data[a] if a < there and (whole or way == "own") else 0)
                    cut += a < there and not whole and way == "shared"
                if name == "through_phi":
                    want = [want[0] if i & 1 else want[1]]
                elif name not in lone:
                    want.append(data[at[0] + 1] if want[0] else 0)  # behind the first field's check, as in the shader
                have = got[i * per:(i + 1) * per]
                checked += len(want)
                if want != have:
                    bad += 1
                    print(f"{name}, {way}, number {n:#x}: {[f'{v:08x}' for v in have]}\n   not {[f'{v:08x}' for v in want]}")
            if any(v != 0xABABABAB for v in got[len(numbers) * per:]):
                bad += 1
                print(f"{name}, {way}: written past the results")
    print(f"fields of elements: {checked} words read or written behind shared and own checks, {cut} read in elements that are only partly "
          "there: " + ("FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
