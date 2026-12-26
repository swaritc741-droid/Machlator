#!/usr/bin/env python3
"""SIMD-group matrices (air_lower_matrix.cpp) by their results: small kernels written here as LLVM IR, translated, run on
this PC's graphics card (gpu_exec.c, waves of 32 and of 64 lanes) and compared with the products worked out here.

The numbers are small whole ones, so that halves hold every sum exactly. Says so and passes without a graphics card.

    python tests/test_shaders/matrix_exec_test.py
"""
import random
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "tools"))
import run_air_corpus as corpus  # noqa: E402
import toolchain  # noqa: E402
from local_ptr_phi_contract_test import PRELUDE, wrap_bitcode  # noqa: E402

GROUPS, SIMD = 3, 4  # groups of 128 threads
IN, OUT = 512, 1024  # elements a SIMD-group reads and writes

IR = PRELUDE + r'''
@st = internal addrspace(3) global [2048 x T] undef, align 4
%M = type { <64 x T> }
declare <64 x T> @air.simdgroup_matrix_8x8_load.v64S.p1S(ptr addrspace(1), <2 x i64>, <2 x i64>, <2 x i64>)
declare <64 x T> @air.simdgroup_matrix_8x8_load.v64S.p3S(ptr addrspace(3), <2 x i64>, <2 x i64>, <2 x i64>)
declare void @air.simdgroup_matrix_8x8_store.v64S.p1S(<64 x T>, ptr addrspace(1), <2 x i64>, <2 x i64>, <2 x i64>)
declare void @air.simdgroup_matrix_8x8_store.v64S.p3S(<64 x T>, ptr addrspace(3), <2 x i64>, <2 x i64>, <2 x i64>)
declare <64 x T> @air.simdgroup_matrix_8x8_init_filled.v64S.S(T)
declare <64 x T> @air.simdgroup_matrix_8x8_multiply.v64S.v64S.v64S(<64 x T>, <64 x T>)
declare <64 x T> @air.simdgroup_matrix_8x8_multiply_accumulate.v64S.v64S.v64S.v64S(<64 x T>, <64 x T>, <64 x T>)
declare void @air.simdgroup.barrier(i32, i32)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)

define void @k(ptr addrspace(1) %in0, ptr addrspace(1) %out0, i32 %group, i32 %sg, i32 %nsg, i32 %lane) {
entry:
  %arr = alloca [2 x %M], align 128
  %orig = alloca %M, align 128
  %copy = alloca %M, align 128
  %orig2 = alloca %M, align 128
  %copy2 = alloca %M, align 128
  %g = mul i32 %group, %nsg
  %n = add i32 %g, %sg
  %ni = mul i32 %n, 512
  %no = mul i32 %n, 1024
  %ni6 = zext i32 %ni to i64
  %no6 = zext i32 %no to i64
  %in = getelementptr inbounds T, ptr addrspace(1) %in0, i64 %ni6
  %out = getelementptr inbounds T, ptr addrspace(1) %out0, i64 %no6
  ; 0: a load stored as it is; 1: a transposed load
  %in1 = getelementptr inbounds T, ptr addrspace(1) %in, i64 64
  %out1 = getelementptr inbounds T, ptr addrspace(1) %out, i64 64
  %a = call <64 x T> @air.simdgroup_matrix_8x8_load.v64S.p1S(ptr addrspace(1) %in, <2 x i64> <i64 8, i64 8>, <2 x i64> <i64 1, i64 8>, <2 x i64> zeroinitializer)
  %bt = call <64 x T> @air.simdgroup_matrix_8x8_load.v64S.p1S(ptr addrspace(1) %in1, <2 x i64> <i64 8, i64 8>, <2 x i64> <i64 8, i64 1>, <2 x i64> zeroinitializer)
  call void @air.simdgroup_matrix_8x8_store.v64S.p1S(<64 x T> %a, ptr addrspace(1) %out, <2 x i64> <i64 8, i64 8>, <2 x i64> <i64 1, i64 8>, <2 x i64> zeroinitializer)
  call void @air.simdgroup_matrix_8x8_store.v64S.p1S(<64 x T> %bt, ptr addrspace(1) %out1, <2 x i64> <i64 8, i64 8>, <2 x i64> <i64 1, i64 8>, <2 x i64> zeroinitializer)
  ; 2: A Bt; 3: Bt A; 4: (A Bt) A, a product on the left; 5: A (A Bt), on the right; 6: both, and C added
  %p = call <64 x T> @air.simdgroup_matrix_8x8_multiply.v64S.v64S.v64S(<64 x T> %a, <64 x T> %bt)
  %q = call <64 x T> @air.simdgroup_matrix_8x8_multiply.v64S.v64S.v64S(<64 x T> %bt, <64 x T> %a)
  %l = call <64 x T> @air.simdgroup_matrix_8x8_multiply.v64S.v64S.v64S(<64 x T> %p, <64 x T> %a)
  %r = call <64 x T> @air.simdgroup_matrix_8x8_multiply.v64S.v64S.v64S(<64 x T> %a, <64 x T> %p)
  %c = call <64 x T> @air.simdgroup_matrix_8x8_init_filled.v64S.S(T 3.000000e+00)
  %b = call <64 x T> @air.simdgroup_matrix_8x8_multiply_accumulate.v64S.v64S.v64S.v64S(<64 x T> %p, <64 x T> %q, <64 x T> %c)
  STORE(p, 128)
  STORE(q, 192)
  STORE(l, 256)
  STORE(r, 320)
  STORE(b, 384)
  ; 7: through threadgroup memory: stored at (8, 8) of 16 x 16, A loaded again from there and multiplied with a filled one
  %so = mul i32 %sg, 256
  %so6 = zext i32 %so to i64
  %tg = getelementptr inbounds [2048 x T], ptr addrspace(3) @st, i64 0, i64 %so6
  call void @air.simdgroup_matrix_8x8_store.v64S.p3S(<64 x T> %a, ptr addrspace(3) %tg, <2 x i64> <i64 16, i64 16>, <2 x i64> <i64 1, i64 16>, <2 x i64> <i64 8, i64 8>)
  call void @air.simdgroup.barrier(i32 2, i32 4)
  %t = call <64 x T> @air.simdgroup_matrix_8x8_load.v64S.p3S(ptr addrspace(3) %tg, <2 x i64> <i64 16, i64 16>, <2 x i64> <i64 1, i64 16>, <2 x i64> <i64 8, i64 8>)
  %tb = call <64 x T> @air.simdgroup_matrix_8x8_multiply.v64S.v64S.v64S(<64 x T> %t, <64 x T> %bt)
  %tc = call <64 x T> @air.simdgroup_matrix_8x8_multiply_accumulate.v64S.v64S.v64S.v64S(<64 x T> %c, <64 x T> %t, <64 x T> %tb)
  STORE(tc, 448)
  HOP
pre:
  br label %fill
  ; 8, 9: an array of two matrices, filled and used in loops of two rounds (the compiler's flag and counter)
fill:
  %f1 = phi i1 [ true, %pre ], [ false, %fill ]
  %i1 = phi i32 [ 0, %pre ], [ 1, %fill ]
  %i1w = zext i32 %i1 to i64
  %at = shl i64 %i1w, 6
  %at2 = add i64 %at, 128
  %inp = getelementptr inbounds T, ptr addrspace(1) %in, i64 %at2
  %m = call <64 x T> @air.simdgroup_matrix_8x8_load.v64S.p1S(ptr addrspace(1) %inp, <2 x i64> <i64 8, i64 8>, <2 x i64> <i64 1, i64 8>, <2 x i64> zeroinitializer)
  %slot = getelementptr inbounds [2 x %M], ptr %arr, i64 0, i64 %i1w, i32 0
  store <64 x T> %m, ptr %slot, align 128
  br i1 %f1, label %fill, label %use
use:
  %f2 = phi i1 [ true, %fill ], [ false, %use ]
  %i2 = phi i32 [ 0, %fill ], [ 1, %use ]
  %i2w = zext i32 %i2 to i64
  %slot2 = getelementptr inbounds [2 x %M], ptr %arr, i64 0, i64 %i2w, i32 0
  %m2 = load <64 x T>, ptr %slot2, align 128
  %u = call <64 x T> @air.simdgroup_matrix_8x8_multiply.v64S.v64S.v64S(<64 x T> %a, <64 x T> %m2)
  %ot = shl i64 %i2w, 6
  %ot2 = add i64 %ot, 512
  %oup = getelementptr inbounds T, ptr addrspace(1) %out, i64 %ot2
  call void @air.simdgroup_matrix_8x8_store.v64S.p1S(<64 x T> %u, ptr addrspace(1) %oup, <2 x i64> <i64 8, i64 8>, <2 x i64> <i64 1, i64 8>, <2 x i64> zeroinitializer)
  br i1 %f2, label %use, label %own
  ; 10: a thread's own two elements, by its lane
own:
  %e0 = extractelement <64 x T> %a, i64 0
  %e1 = extractelement <64 x T> %a, i64 1
  %l6 = zext i32 %lane to i64
  %l2 = shl i64 %l6, 1
  %o0 = add i64 %l2, 640
  %o1 = add i64 %l2, 641
  %p0 = getelementptr inbounds T, ptr addrspace(1) %out, i64 %o0
  %p1 = getelementptr inbounds T, ptr addrspace(1) %out, i64 %o1
  store T %e0, ptr addrspace(1) %p0, align 2
  store T %e1, ptr addrspace(1) %p1, align 2
  ; 11, 12: a matrix behind a copy of the variable that holds it, by memcpy and as a struct
  %in.orig = getelementptr inbounds %M, ptr %orig, i64 0, i32 0
  %in.copy = getelementptr inbounds %M, ptr %copy, i64 0, i32 0
  %bu = call <64 x T> @air.simdgroup_matrix_8x8_load.v64S.p1S(ptr addrspace(1) %in1, <2 x i64> <i64 8, i64 8>, <2 x i64> <i64 8, i64 1>, <2 x i64> zeroinitializer)
  store <64 x T> %bu, ptr %in.orig, align 128
  call void @llvm.memcpy.p0.p0.i64(ptr align 128 %copy, ptr align 128 %orig, i64 MSIZE, i1 false)
  %y = load <64 x T>, ptr %in.copy, align 128
  %x = call <64 x T> @air.simdgroup_matrix_8x8_multiply.v64S.v64S.v64S(<64 x T> %a, <64 x T> %y)
  STORE(x, 704)
  %in.orig2 = getelementptr inbounds %M, ptr %orig2, i64 0, i32 0
  %in.copy2 = getelementptr inbounds %M, ptr %copy2, i64 0, i32 0
  %bv = call <64 x T> @air.simdgroup_matrix_8x8_load.v64S.p1S(ptr addrspace(1) %in1, <2 x i64> <i64 8, i64 8>, <2 x i64> <i64 8, i64 1>, <2 x i64> zeroinitializer)
  store <64 x T> %bv, ptr %in.orig2, align 128
  %whole = load %M, ptr %orig2, align 128
  store %M %whole, ptr %copy2, align 128
  %w = load <64 x T>, ptr %in.copy2, align 128
  %v = call <64 x T> @air.simdgroup_matrix_8x8_multiply.v64S.v64S.v64S(<64 x T> %w, <64 x T> %a)
  STORE(v, 768)
  br label %three
  ; 13, 14, 15: the flag and the counter in a loop of three rounds, where they say "the first one" and nothing more
three:
  %f3 = phi i1 [ true, %own ], [ false, %three ]
  %i3 = phi i32 [ 0, %own ], [ 1, %three ]
  %k3 = phi i64 [ 0, %own ], [ %k4, %three ]
  %i3w = zext i32 %i3 to i64
  %slot3 = getelementptr inbounds [2 x %M], ptr %arr, i64 0, i64 %i3w, i32 0
  %m3 = load <64 x T>, ptr %slot3, align 128
  %d3 = uitofp i32 %i3 to T
  %n3 = call <64 x T> @air.simdgroup_matrix_8x8_init_filled.v64S.S(T %d3)
  %z = call <64 x T> @air.simdgroup_matrix_8x8_multiply_accumulate.v64S.v64S.v64S.v64S(<64 x T> %a, <64 x T> %m3, <64 x T> %n3)
  %ot3 = shl i64 %k3, 6
  %ot4 = add i64 %ot3, 832
  %ot5 = select i1 %f3, i64 832, i64 %ot4
  %oup3 = getelementptr inbounds T, ptr addrspace(1) %out, i64 %ot5
  call void @air.simdgroup_matrix_8x8_store.v64S.p1S(<64 x T> %z, ptr addrspace(1) %oup3, <2 x i64> <i64 8, i64 8>, <2 x i64> <i64 1, i64 8>, <2 x i64> zeroinitializer)
  %k4 = add i64 %k3, 1
  %more = icmp ult i64 %k4, 3
  br i1 %more, label %three, label %end
end:
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6, !7, !8}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"half", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"half", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"group"}
!6 = !{i32 3, !"air.simdgroup_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"sg"}
!7 = !{i32 4, !"air.simdgroups_per_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"nsg"}
!8 = !{i32 5, !"air.thread_index_in_simdgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"lane"}
'''


def module(half: bool, switch: bool) -> str:
    out = []
    for line in IR.splitlines():
        if line.startswith("  STORE("):
            name, at = line.strip()[6:-1].split(", ")
            out.append(f"  %{name}.o = getelementptr inbounds T, ptr addrspace(1) %out, i64 {at}")
            line = (f"  call void @air.simdgroup_matrix_8x8_store.v64S.p1S(<64 x T> %{name}, ptr addrspace(1) %{name}.o, "
                    "<2 x i64> <i64 8, i64 8>, <2 x i64> <i64 1, i64 8>, <2 x i64> zeroinitializer)")
        out.append(line)
    text = "\n".join(out).replace("MSIZE", "128" if half else "256")
    text = text.replace("HOP", "switch i32 %lane, label %pre [ i32 77, label %odd ]\nodd:\n  br label %pre" if switch else "br label %pre")
    if half:
        text = text.replace("T 3.000000e+00", "T 0xH4200")
    for old, new in ((".v64S", ".v64f16" if half else ".v64f32"), (".p1S", ".p1f16" if half else ".p1f32"),
                     (".p3S", ".p3f16" if half else ".p3f32"), (".S(", ".f16(" if half else ".f32("),
                     (" x T", " x half" if half else " x float"), ("(T", "(half" if half else "(float"),
                     (" T ", " half " if half else " float "), (" T,", " half," if half else " float,"), (" to T", " to half" if half else " to float")):
        text = text.replace(old, new)
    return text


def mul(a, b, c=0):
    return [[c + sum(a[r][k] * b[k][q] for k in range(8)) for q in range(8)] for r in range(8)]


def expected(x):
    grid = lambda at: [x[at + 8 * r:at + 8 * r + 8] for r in range(8)]
    a, b, m0, m1 = (grid(64 * k) for k in range(4))
    bt = [list(r) for r in zip(*b)]
    p, q, three = mul(a, bt), mul(bt, a), [[3] * 8 for _ in range(8)]
    tb, ca = mul(a, bt), mul(three, a)
    tc = [[tb[r][k] + ca[r][k] for k in range(8)] for r in range(8)]
    out = [v for m in (a, bt, p, q, mul(p, a), mul(a, p), mul(p, q, 3), tc, mul(a, m0), mul(a, m1)) for r in m for v in r]
    for lane in range(32):  # the layout programs count on
        row, col = (lane >> 4 & 1) * 4 + (lane >> 1 & 3), (lane >> 3 & 1) * 4 + (lane & 1) * 2
        out += [a[row][col], a[row][col + 1]]
    return out + [v for m in (p, q, mul(a, m0), mul(a, m1, 1), mul(a, m1, 1)) for r in m for v in r]


def main() -> int:
    if sys.platform != "win32":
        print("runs on Windows only (gpu_exec.c): not run")
        return 0
    tc = toolchain.find()
    llvm_as, val = tc.ndk_tool("llvm-as"), corpus.find_spirv_val()
    work = corpus.WORK / "matrix_exec"
    in_dir, out_dir, inc = work / "in", work / "out", work / "include"
    for d in (in_dir, out_dir, inc):
        d.mkdir(parents=True, exist_ok=True)
    for kind in ("half", "float", "half_switch", "float_switch"):  # a switch: the control flow is written another way
        ll, bc = work / f"{kind}.ll", work / f"{kind}.bc"
        ll.write_text(module(kind[0] == "h", "_" in kind), encoding="utf-8")
        subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
        (in_dir / f"0000_cs_{kind}_cs_abcdef0123456789.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))
    res = subprocess.run([str(corpus.build()), str(in_dir), str(out_dir)], capture_output=True, text=True)
    sysroot = Path(llvm_as).parents[1] / "sysroot" / "usr" / "include"
    for name in ("vulkan", "vk_video"):  # by themselves: the rest of that folder is Android's C library
        if (sysroot / name).is_dir():
            (inc / name).mkdir(exist_ok=True)
            for h in (sysroot / name).glob("*.h"):
                (inc / name / h.name).write_bytes(h.read_bytes())
    exe = work / "gpu_exec.exe"
    subprocess.run(["zig", "cc", "-target", "x86_64-windows-gnu", "-O1", "-w", "-I", str(inc), str(HERE / "gpu_exec.c"), "-o",
                    str(exe)], check=True)
    rnd, bad, ran = random.Random(3), 0, 0
    total = GROUPS * SIMD
    data = [[rnd.choice((-1, 0, 1, 1)) for _ in range(IN)] for _ in range(total)]
    for kind, fmt, size in (("half", "e", 2), ("float", "f", 4), ("half_switch", "e", 2), ("float_switch", "f", 4)):
        spv = out_dir / f"0000_cs_{kind}_cs_abcdef0123456789.spv"
        if not spv.exists() or f"{spv.stem}.air.bc\tcs\tok" not in res.stdout:
            print(f"{kind}: not translated: {res.stdout.strip()[:300]}")
            return 1
        chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
        if chk.returncode:
            print(f"{kind}: invalid SPIR-V: {(chk.stderr or chk.stdout).strip()}")
            bad += 1
        flat = [v for d in data for v in d]
        out_at = 4096 + (len(flat) * size + 4095 & ~4095)
        image = bytes(4096) + struct.pack(f"<{len(flat)}{fmt}", *flat)
        image = image.ljust(out_at, b"\0") + b"\xAB" * (total * OUT * size)
        (work / "mem.bin").write_bytes(image)
        for wave in (32, 64):
            r = subprocess.run([str(exe), str(spv), str(32 * SIMD), str(GROUPS), str(work / "mem.bin"), str(work / "out.bin"), "4096",
                                str(out_at)], capture_output=True, text=True, timeout=60, env={"WAVE": str(wave), **__import__("os").environ})
            if r.returncode == 3:
                print("no graphics card here: not run")
                return 0
            if r.returncode:
                print(f"{kind}, waves of {wave}: failed ({r.returncode}) {r.stderr.strip()}")
                bad += 1
                continue
            got = struct.unpack(f"<{total * OUT}{fmt}", (work / "out.bin").read_bytes()[out_at:])
            ran += 1
            for n in range(total):
                want = expected(data[n])
                have = got[n * OUT:n * OUT + len(want)]
                wrong = sorted({i // 64 for i, (w, h) in enumerate(zip(want, have)) if w != h})
                if wrong:
                    bad += 1
                    print(f"{kind}, waves of {wave}, SIMD-group {n}: results {wrong} are wrong")
    print(f"SIMD-group matrices: {ran} runs of 16 results by {total} SIMD-groups: " + ("FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())