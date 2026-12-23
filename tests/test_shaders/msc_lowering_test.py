#!/usr/bin/env python3
"""Lowering of forms Metal Shader Converter emits, on small modules written here (LLVM IR text, no game's shader).

- an i64 scratch cell used as two 32-bit lanes (retype_scratch_allocas), written by halves or as a whole;
- a <4 x i64> cell that holds the expected value of a compare-exchange, whose result is used;
- air.get_sample_position;
- repeated texture fences (merge_image_fences_spirv).

And forms of Apple's compiler met in nxnative's shaders (Mario Kart 8):
- constant arrays kept as a packed struct of the filled part and the zeros (join_split_arrays);
- one colour output declared as float4 / uint4 / int4, each behind a function constant (air.static_init computes the
  predicates): only the one switched on is there.

And a depth returned in a struct by a shader that discards: stored as it was computed, not by way of the struct, which
Qualcomm's compiler refuses or crashes on (Baldur's Gate 3's hair).

Every module must translate and pass spirv-val; the count of the instructions a case is about is checked as well.
"""
import collections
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

BUF_META = r'''
!air.kernel = !{!0}
!0 = !{ptr @NAME, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
'''

PAIR_BY_HALVES = PRELUDE + r'''
%Pair = type { i32, i32 }
define void @pair_by_halves(ptr addrspace(1) %b) {
entry:
  %cell = alloca i64, align 8
  %a = load i32, ptr addrspace(1) %b, align 4
  store i32 %a, ptr %cell, align 8
  %hi = getelementptr inbounds %Pair, ptr %cell, i64 0, i32 1
  store i32 7, ptr %hi, align 4
  %w = load i64, ptr %cell, align 8
  %s = lshr i64 %w, 32
  %t = trunc i64 %s to i32
  store i32 %t, ptr addrspace(1) %b, align 4
  ret void
}
''' + BUF_META.replace("NAME", "pair_by_halves")

PAIR_AS_WHOLE = PRELUDE + r'''
%Pair = type { i32, float }
define void @pair_as_whole(ptr addrspace(1) %b) {
entry:
  %cell = alloca i64, align 8
  %a = load i32, ptr addrspace(1) %b, align 4
  %z = zext i32 %a to i64
  %m = mul i64 %z, 4294967299
  store i64 %m, ptr %cell, align 8
  %lo = load i32, ptr %cell, align 8
  %hi = getelementptr inbounds %Pair, ptr %cell, i64 0, i32 1
  %h = load i32, ptr %hi, align 4
  %x = xor i32 %lo, %h
  store i32 %x, ptr addrspace(1) %b, align 4
  ret void
}
''' + BUF_META.replace("NAME", "pair_as_whole")

CMPXCHG_USED = PRELUDE + r'''
declare i32 @air.atomic.global.cmpxchg.weak.i32(ptr addrspace(1), ptr, i32, i32, i32, i32, i1)
define void @cmpxchg_used(ptr addrspace(1) %b) {
entry:
  %cell = alloca <4 x i64>, align 32
  store i32 5, ptr %cell, align 32
  %r = call i32 @air.atomic.global.cmpxchg.weak.i32(ptr addrspace(1) %b, ptr %cell, i32 9, i32 0, i32 0, i32 2, i1 true)
  %eq = icmp eq i32 %r, 5
  %v = select i1 %eq, i32 1, i32 2
  %e = getelementptr inbounds i32, ptr addrspace(1) %b, i64 1
  store i32 %v, ptr addrspace(1) %e, align 4
  ret void
}
''' + BUF_META.replace("NAME", "cmpxchg_used")

SAMPLE_POSITION = PRELUDE + r'''
declare <2 x float> @air.get_sample_position.v2f32(i32, i32)
define <4 x float> @sample_position() {
entry:
  %p = call <2 x float> @air.get_sample_position.v2f32(i32 3, i32 0)
  %x = extractelement <2 x float> %p, i64 0
  %c = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i64 0
  ret <4 x float> %c
}
!air.fragment = !{!0}
!0 = !{ptr @sample_position, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!3 = !{}
'''

FENCES = PRELUDE + r'''
%tex = type opaque
declare void @air.fence_texture_2d(ptr addrspace(1))
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, i32, i32)
declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)
define void @fences(ptr addrspace(1) %t) {
entry:
  call void @air.fence_texture_2d(ptr addrspace(1) %t)
  %r = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t, <2 x i32> zeroinitializer, i32 0, i32 3)
  call void @air.fence_texture_2d(ptr addrspace(1) %t)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %t, <2 x i32> zeroinitializer, <4 x float> %v, i32 0, i32 3)
  call void @air.fence_texture_2d(ptr addrspace(1) %t)
  call void @air.fence_texture_2d(ptr addrspace(1) %t)
  %r2 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t, <2 x i32> <i32 1, i32 1>, i32 0, i32 3)
  %v2 = extractvalue { <4 x float>, i8 } %r2, 0
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %t, <2 x i32> <i32 2, i32 2>, <4 x float> %v2, i32 0, i32 3)
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @fences, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_name", !"texture2d<float, read_write>", !"air.arg_name", !"t"}
'''

# stage, IR, {opcode: how many there must be}
SPLIT_ARRAY = PRELUDE + r'''
@table = internal unnamed_addr addrspace(2) constant <{ [5 x i8], [3 x i8] }> <{ [5 x i8] c"\01\02\03\04\05", [3 x i8] zeroinitializer }>, align 1
@single = internal unnamed_addr addrspace(2) constant <{ float, float, [6 x float] }> <{ float 1.0, float 2.0, [6 x float] zeroinitializer }>, align 4
@pairs = internal unnamed_addr addrspace(2) constant <{ [2 x i32], [7 x [2 x i32]] }> <{ [2 x i32] [i32 3, i32 4], [7 x [2 x i32]] zeroinitializer }>, align 4
define void @split_array(ptr addrspace(1) %b) {
entry:
  %a = load i32, ptr addrspace(1) %b, align 4
  %m = and i32 %a, 7
  %i = zext i32 %m to i64
  %p = getelementptr inbounds [8 x i8], ptr addrspace(2) @table, i64 0, i64 %i
  %c = load i8, ptr addrspace(2) %p, align 1
  %x = zext i8 %c to i32
  %q = getelementptr inbounds [8 x float], ptr addrspace(2) @single, i64 0, i64 %i
  %f = load float, ptr addrspace(2) %q, align 4
  %y = fptoui float %f to i32
  %r = getelementptr inbounds [8 x [2 x i32]], ptr addrspace(2) @pairs, i64 0, i64 %i, i64 1
  %z = load i32, ptr addrspace(2) %r, align 4
  %s = add i32 %x, %y
  %t = add i32 %s, %z
  store i32 %t, ptr addrspace(1) %b, align 4
  ret void
}
''' + BUF_META.replace("NAME", "split_array")

GATED_OUTPUTS = PRELUDE + r'''
@ui.MTL_FC_INIT_208_b = internal unnamed_addr addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@pred_f = internal addrspace(2) global i8 0, align 1
@pred_u = internal addrspace(2) global i8 0, align 1
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @init, ptr null }]
declare i8 @air.normalize_function_constant_predicate.i8(i8)
define internal void @init() section "air.static_init" {
  %u = load i8, ptr addrspace(2) @ui.MTL_FC_INIT_208_b, align 1
  %n = icmp eq i8 %u, 0
  %f = zext i1 %n to i8
  %pf = call i8 @air.normalize_function_constant_predicate.i8(i8 %f)
  store i8 %pf, ptr addrspace(2) @pred_f, align 1
  %pu = call i8 @air.normalize_function_constant_predicate.i8(i8 %u)
  store i8 %pu, ptr addrspace(2) @pred_u, align 1
  ret void
}
define <{ <4 x float>, <4 x i32> }> @gated_outputs() {
entry:
  %a = insertvalue <{ <4 x float>, <4 x i32> }> undef, <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>, 0
  %b = insertvalue <{ <4 x float>, <4 x i32> }> %a, <4 x i32> <i32 1, i32 2, i32 3, i32 4>, 1
  ret <{ <4 x float>, <4 x i32> }> %b
}
!air.fragment = !{!0}
!air.function_constants = !{!7}
!0 = !{ptr @gated_outputs, !1, !6}
!1 = !{!2, !4}
!2 = !{!"air.function_constant", !3, !"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"o_f"}
!3 = !{ptr addrspace(2) @pred_f, !"bool", !"f"}
!4 = !{!"air.function_constant", !5, !"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"uint4", !"air.arg_name", !"o_u"}
!5 = !{ptr addrspace(2) @pred_u, !"bool", !"u"}
!6 = !{}
!7 = !{ptr addrspace(2) @ui.MTL_FC_INIT_208_b, !"bool", !"ui", i32 208, i1 false}
'''

# A fragment function that discards and returns its depth in a struct (alone; before a colour; put in before a branch; one
# of two structs, which is read as it was).
DEPTH_META = r'''
declare void @air.discard_fragment()
!air.fragment = !{!0}
!0 = !{ptr @NAME, !1, !4}
!1 = !{OUTPUTS}
!2 = !{!"air.depth", !"air.depth_qualifier", !"air.any", !"air.arg_type_name", !"float", !"air.arg_name", !"d"}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!4 = !{!5}
!5 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
'''

DEPTH_ALONE = PRELUDE + r'''
define <{ float }> @depth_alone(<4 x float> %p) {
entry:
  %x = extractelement <4 x float> %p, i64 0
  %z = extractelement <4 x float> %p, i64 2
  %c = fcmp olt float %x, 8.0
  br i1 %c, label %cut, label %out
cut:
  call void @air.discard_fragment()
  br label %out
out:
  %r = insertvalue <{ float }> undef, float %z, 0
  ret <{ float }> %r
}
''' + DEPTH_META.replace("NAME", "depth_alone").replace("OUTPUTS", "!2")

DEPTH_BEFORE_COLOUR = PRELUDE + r'''
define <{ float, <4 x float> }> @depth_before_colour(<4 x float> %p) {
entry:
  %x = extractelement <4 x float> %p, i64 0
  %z = extractelement <4 x float> %p, i64 2
  %c = fcmp olt float %x, 8.0
  br i1 %c, label %cut, label %out
cut:
  call void @air.discard_fragment()
  br label %out
out:
  %a = insertvalue <{ float, <4 x float> }> undef, float %z, 0
  %r = insertvalue <{ float, <4 x float> }> %a, <4 x float> %p, 1
  ret <{ float, <4 x float> }> %r
}
''' + DEPTH_META.replace("NAME", "depth_before_colour").replace("OUTPUTS", "!2, !3")

DEPTH_FROM_ELSEWHERE = PRELUDE + r'''
define <{ float }> @depth_from_elsewhere(<4 x float> %p) {
entry:
  %x = extractelement <4 x float> %p, i64 0
  %z = extractelement <4 x float> %p, i64 2
  %r = insertvalue <{ float }> undef, float %z, 0
  %c = fcmp olt float %x, 8.0
  br i1 %c, label %cut, label %out
cut:
  call void @air.discard_fragment()
  br label %out
out:
  ret <{ float }> %r
}
''' + DEPTH_META.replace("NAME", "depth_from_elsewhere").replace("OUTPUTS", "!2")

DEPTH_OF_TWO = PRELUDE + r'''
define <{ float }> @depth_of_two(<4 x float> %p) {
entry:
  %x = extractelement <4 x float> %p, i64 0
  %z = extractelement <4 x float> %p, i64 2
  %c = fcmp olt float %x, 8.0
  br i1 %c, label %cut, label %near
cut:
  call void @air.discard_fragment()
  %a = insertvalue <{ float }> undef, float %z, 0
  br label %out
near:
  %b = insertvalue <{ float }> undef, float %x, 0
  br label %out
out:
  %r = phi <{ float }> [ %a, %cut ], [ %b, %near ]
  ret <{ float }> %r
}
''' + DEPTH_META.replace("NAME", "depth_of_two").replace("OUTPUTS", "!2")

CASES = {
    "pair_by_halves": ("cs", PAIR_BY_HALVES, {}),
    "pair_as_whole": ("cs", PAIR_AS_WHOLE, {}),
    "cmpxchg_used": ("cs", CMPXCHG_USED, {230: 1}),  # OpAtomicCompareExchange
    "sample_position": ("fs", SAMPLE_POSITION, {}),
    "fences": ("cs", FENCES, {225: 2, 99: 2}),  # four OpMemoryBarrier, two of them repeats; both OpImageWrite kept
    "split_array": ("cs", SPLIT_ARRAY, {}),  # valid at all: the index of a struct member would have to be a constant
    "gated_outputs": ("fs", GATED_OUTPUTS, {62: 1}),  # one OpStore: the float4 output, the constant is not set
    # OpCompositeExtract 81: two of the entry's prologue, x and z of the position; one more for every member that is read
    # out of the returned struct.
    "depth_alone": ("fs", DEPTH_ALONE, {81: 4, 62: 1}),
    "depth_before_colour": ("fs", DEPTH_BEFORE_COLOUR, {81: 5, 62: 2}),
    "depth_from_elsewhere": ("fs", DEPTH_FROM_ELSEWHERE, {81: 4, 62: 1}),
    "depth_of_two": ("fs", DEPTH_OF_TWO, {81: 5, 62: 1}),
}


def opcodes(spv: bytes) -> collections.Counter:
    w = struct.unpack(f"<{len(spv) // 4}I", spv)
    n, i = collections.Counter(), 5
    while i < len(w):
        n[w[i] & 0xFFFF] += 1
        i += w[i] >> 16
    return n


def main() -> int:
    llvm_as, val = toolchain.find().ndk_tool("llvm-as"), corpus.find_spirv_val()
    if not llvm_as.exists() or not val:
        print(f"needs llvm-as ({llvm_as}) and spirv-val ({val})", file=sys.stderr)
        return 2
    work = corpus.WORK / "msc_lowering"
    in_dir, out_dir = work / "in", work / "out"
    for d in (in_dir, out_dir):
        d.mkdir(parents=True, exist_ok=True)
        for old in d.iterdir():
            old.unlink()
    names = {}
    for case, (stage, ir, _) in CASES.items():
        name = names[case] = f"0000_{stage}_{case}_{stage}_abcdef0123456789"
        ll, bc = work / f"{case}.ll", work / f"{case}.bc"
        ll.write_text(ir, encoding="utf-8")
        subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
        (in_dir / f"{name}.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))
    res = subprocess.run([str(corpus.build()), str(in_dir), str(out_dir)], capture_output=True, text=True)
    lines = {x.split("\t")[0]: x.split("\t") for x in res.stdout.splitlines() if "\t" in x}
    bad = []
    for case, (_, _, want) in CASES.items():
        parts = lines.get(names[case] + ".air.bc", [])
        if len(parts) < 3 or parts[2] != "ok":
            bad.append(f"{case}: translation failed: {parts[3] if len(parts) > 3 else res.stderr[-300:]}")
            continue
        spv = out_dir / f"{names[case]}.spv"
        chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
        if chk.returncode != 0:
            bad.append(f"{case}: invalid SPIR-V: {(chk.stderr or chk.stdout).strip()}")
        have = opcodes(spv.read_bytes())
        for op, n in want.items():
            if have[op] != n:
                bad.append(f"{case}: opcode {op}: {have[op]}, expected {n}")
    for failure in bad:
        print("FAILED", failure)
    print(f"Metal Shader Converter forms: {len(CASES) - len({b.split(':')[0] for b in bad})} of {len(CASES)} cases pass")
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
