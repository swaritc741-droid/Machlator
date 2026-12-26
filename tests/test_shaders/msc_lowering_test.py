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

And of the shaders of Metal 4's compiler (nxnative's Zelda): the mask of running threads, quad_broadcast, a depth cube
compared at the level of the derivatives, the atomic add of a float, integers of odd widths, texel reads beside a branch to
the block that has the read sampler's number; and the argument buffer of a mesh function, which its encoder is made from.

And a depth returned in a struct by a shader that discards: stored as it was computed, not by way of the struct, which
Qualcomm's compiler refuses or crashes on (Baldur's Gate 3's hair).

Every module must translate and pass spirv-val; the count of the instructions a case is about is checked as well.
"""
import collections
import os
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

ACTIVE_LOOP = PRELUDE + r'''
declare i64 @air.simd_active_threads_mask.i64()
define void @active_loop(ptr addrspace(1) %b) {
entry:
  %n = load i32, ptr addrspace(1) %b, align 4
  br label %head
head:
  %i = phi i32 [ 0, %entry ], [ %j, %body ]
  %m = call i64 @air.simd_active_threads_mask.i64()
  %none = icmp eq i64 %m, 0
  br i1 %none, label %out, label %body
body:
  %j = add i32 %i, 3
  %more = icmp ult i32 %j, %n
  br i1 %more, label %head, label %out
out:
  %r = phi i32 [ %i, %head ], [ %j, %body ]
  store i32 %r, ptr addrspace(1) %b, align 4
  ret void
}
''' + BUF_META.replace("NAME", "active_loop")

ACTIVE_VALUE = PRELUDE + r'''
declare i64 @air.simd_active_threads_mask.i64()
define void @active_value(ptr addrspace(1) %b) {
entry:
  %m = call i64 @air.simd_active_threads_mask.i64()
  %t = trunc i64 %m to i32
  store i32 %t, ptr addrspace(1) %b, align 4
  ret void
}
''' + BUF_META.replace("NAME", "active_value")

FLOAT_ADD = PRELUDE + r'''
declare float @air.atomic.global.add.f32(ptr addrspace(1), float, i32, i32, i1)
declare float @air.atomic.global.max.f32(ptr addrspace(1), float, i32, i32, i1)
define void @float_add(ptr addrspace(1) %b) {
entry:
  %p = getelementptr inbounds float, ptr addrspace(1) %b, i64 1
  %a = call float @air.atomic.global.add.f32(ptr addrspace(1) %p, float 1.5, i32 0, i32 2, i1 true)
  %c = call float @air.atomic.global.add.f32(ptr addrspace(1) %b, float %a, i32 0, i32 2, i1 true)
  %d = call float @air.atomic.global.max.f32(ptr addrspace(1) %b, float %c, i32 0, i32 2, i1 true)
  ret void
}
''' + BUF_META.replace("NAME", "float_add")

ODD_WIDTH = PRELUDE + r'''
declare i27 @llvm.bitreverse.i27(i27)
declare i7 @llvm.bitreverse.i7(i7)
define void @odd_width(ptr addrspace(1) %b) {
entry:
  %a = load i32, ptr addrspace(1) %b, align 4
  %t = trunc i32 %a to i27
  %r = call i27 @llvm.bitreverse.i27(i27 %t)
  %m = and i27 %r, 8388608
  %c = icmp ne i27 %m, 0
  %u = trunc i32 %a to i7
  %v = call i7 @llvm.bitreverse.i7(i7 %u)
  %n = and i7 %v, 4
  %d = icmp ne i7 %n, 0
  %e = and i1 %c, %d
  %z = zext i1 %e to i32
  store i32 %z, ptr addrspace(1) %b, align 4
  ret void
}
''' + BUF_META.replace("NAME", "odd_width")

QUAD = PRELUDE + r'''
declare float @air.quad_broadcast.f32(float, i16)
declare <2 x half> @air.quad_broadcast.v2f16(<2 x half>, i16)
define <4 x float> @quad(<4 x float> %p) {
entry:
  %x = extractelement <4 x float> %p, i64 0
  %a = call float @air.quad_broadcast.f32(float %x, i16 0)
  %b = call float @air.quad_broadcast.f32(float %x, i16 1)
  %d = fsub float %b, %a
  %h = fptrunc float %d to half
  %v = insertelement <2 x half> zeroinitializer, half %h, i64 1
  %w = call <2 x half> @air.quad_broadcast.v2f16(<2 x half> %v, i16 2)
  %e = extractelement <2 x half> %w, i64 1
  %f = fpext half %e to float
  %c = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %f, i64 0
  ret <4 x float> %c
}
!air.fragment = !{!0}
!0 = !{ptr @quad, !1, !4}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!4 = !{!5}
!5 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
'''

CUBE_COMPARE = PRELUDE + r'''
declare { float, i8 } @air.sample_compare_depth_cube.f32(ptr addrspace(1), ptr addrspace(2), i32, <3 x float>, float, i1, float, float, i32)
define <4 x float> @cube_compare(<4 x float> %p, ptr addrspace(1) %t, ptr addrspace(2) %s) {
entry:
  %d = shufflevector <4 x float> %p, <4 x float> undef, <3 x i32> <i32 0, i32 1, i32 2>
  %a = call { float, i8 } @air.sample_compare_depth_cube.f32(ptr addrspace(1) %t, ptr addrspace(2) %s, i32 1, <3 x float> %d, float 0.5, i1 false, float 0.0, float 0.0, i32 0)
  %b = call { float, i8 } @air.sample_compare_depth_cube.f32(ptr addrspace(1) %t, ptr addrspace(2) %s, i32 1, <3 x float> %d, float 0.5, i1 true, float 2.0, float 0.0, i32 0)
  %x = extractvalue { float, i8 } %a, 0
  %y = extractvalue { float, i8 } %b, 0
  %u = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i64 0
  %v = insertelement <4 x float> %u, float %y, i64 1
  ret <4 x float> %v
}
!air.fragment = !{!0}
!0 = !{ptr @cube_compare, !1, !4}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!6 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"depthcube<float, sample>", !"air.arg_name", !"t"}
!7 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
'''


def read_sampler(blocks: int) -> str:
    """A texel read of Metal 4's compiler in a function of so many blocks that one of them has the read sampler's number."""
    body = []
    for i in range(blocks):
        body.append(f"b{i}:\n  %x{i} = phi i32 [ %t, {'%entry' if i == 0 else f'%b{i - 1}'} ]" + (f", [ %y{i - 1}, %c{i - 1} ]" if i else "") +
                    f"\n  %k{i} = icmp ugt i32 %x{i}, {i}\n  br i1 %k{i}, label %c{i}, label %b{i + 1}\nc{i}:\n"
                    f"  %y{i} = mul i32 %x{i}, {i + 3}\n  br label %b{i + 1}\n")
    return PRELUDE + r'''
declare ptr addrspace(2) @air.get_read_sampler()
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
define void @read_sampler(ptr addrspace(1) %b, ptr addrspace(1) %i) {
entry:
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %i, ptr addrspace(2) %s, <2 x i32> zeroinitializer, <2 x i32> <i32 1, i32 2>, i32 0, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  %e = extractelement <4 x float> %v, i64 0
  %t = fptoui float %e to i32
  br label %b0
''' + "".join(body) + f"b{blocks}:\n  %x{blocks} = phi i32 [ %x{blocks - 1}, %b{blocks - 1} ], [ %y{blocks - 1}, %c{blocks - 1} ]\n" + \
        f"  store i32 %x{blocks}, ptr addrspace(1) %b, align 4\n  ret void\n}}\n" + \
        BUF_META.replace("NAME", "read_sampler").replace("!2 = !{!3}", "!2 = !{!3, !4}") + \
        r'''!4 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"i"}
'''


# The parameters of a mesh function: an argument buffer of two pointers at [[buffer(0)]] among them.
MESH_ARGS = PRELUDE + r'''
%args = type { ptr addrspace(2), ptr addrspace(1) }
declare void @air.set_primitive_count_mesh(ptr addrspace(7), i32)
define void @mesh_args(ptr addrspace(2) %a, i32 %i, ptr addrspace(7) %m) {
entry:
  call void @air.set_primitive_count_mesh(ptr addrspace(7) %m, i32 0)
  ret void
}
!air.mesh = !{!0}
!0 = !{ptr @mesh_args, !1, !2}
!1 = !{}
!2 = !{!3, !7, !8}
!3 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !4, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"args", !"air.arg_name", !"a"}
!4 = !{i32 0, i32 8, i32 0, !"float4", !"c", !"air.indirect_argument", !5, i32 8, i32 8, i32 0, !"uint", !"s", !"air.indirect_argument", !6}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"s"}
!7 = !{i32 1, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!8 = !{i32 2, !"air.mesh", !"air.mesh_type_info", !1, !1, i32 3, i32 1, !"air.triangle", !"air.arg_type_name", !"mesh<v, void, 3, 1, topology::triangle>", !"air.arg_name", !"m"}
'''

# case: (stage, IR, what the argument buffer at [[buffer(0)]] must be); nothing else is asked of these functions.
LAYOUTS = {
    "mesh_args": ("ms", MESH_ARGS, "size 16 align 8 c@0/8[id 0 x1 air.buffer] s@8/8[id 1 x1 air.buffer]"),
}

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
    "active_loop": ("cs", ACTIVE_LOOP, {339: 0}),  # compared with 0 alone: no OpGroupNonUniformBallot
    "active_value": ("cs", ACTIVE_VALUE, {339: 1}),
    "float_add": ("cs", FLOAT_ADD, {230: 2, 246: 2, 129: 1, 57: 3}),  # one loop for add, one for max; three calls
    "odd_width": ("cs", ODD_WIDTH, {204: 2}),  # OpBitReverse
    "quad": ("fs", QUAD, {365: 3}),  # OpGroupNonUniformQuadBroadcast
    "cube_compare": ("fs", CUBE_COMPARE, {89: 1, 90: 1}),  # OpImageSampleDref: ImplicitLod, ExplicitLod
    "read_sampler": ("cs", read_sampler(60), {95: 1}),  # OpImageFetch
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
    for case, (stage, ir, _) in (CASES | LAYOUTS).items():
        name = names[case] = f"0000_{stage}_{case}_{stage}_abcdef0123456789"
        ll, bc = work / f"{case}.ll", work / f"{case}.bc"
        ll.write_text(ir, encoding="utf-8")
        subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
        (in_dir / f"{name}.air.bc").write_bytes(wrap_bitcode(bc.read_bytes()))
    res = subprocess.run([str(corpus.build()), str(in_dir), str(out_dir)], capture_output=True, text=True,
                         env=dict(os.environ, MLR_CORPUS_ARGBUF="0"))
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
    for case, (_, _, want) in LAYOUTS.items():
        if f"ARGBUF {names[case]}.air.bc buffer 0: {want}" not in res.stderr:
            have = [x for x in res.stderr.splitlines() if names[case] in x]
            bad.append(f"{case}: argument buffer: {have}, expected {want}")
    for failure in bad:
        print("FAILED", failure)
    total = len(CASES) + len(LAYOUTS)
    print(f"Shader forms: {total - len({b.split(':')[0] for b in bad})} of {total} cases pass")
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
