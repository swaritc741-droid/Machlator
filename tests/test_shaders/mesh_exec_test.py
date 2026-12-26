#!/usr/bin/env python3
"""Mesh and object functions (air_lower_mesh.cpp) by what they draw: small ones written here as LLVM IR, translated, drawn with
on Mesa's software driver inside WSL (mesh_exec.cpp, 64 x 64 pixels offscreen) and compared with the picture worked out here.

What is covered: outputs for a vertex and for a primitive, the latter read by the fragment function (which lists them in
another order); counts from one thread, too large, set after the outputs, and worked out ahead of them; payloads with bytes and arrays; the object
function's threadgroup memory; a function linked to the mesh function, also one with a function, a constant table and a
function constant of its own; a local struct filled and read by byte offsets; drawMeshThreads with a cut grid; lines and points;
SIMD-group functions (their results only where the driver runs waves of 32 or more); the number of threadgroups from a buffer;
threadgroups larger than the driver takes, whose work fewer threads do in passes (metal_runtime_mesh_passes.hpp): every case
is drawn once more with half its threads where its form allows it, and the ones made for it with several numbers of threads.

Every case is drawn without VK_EXT_mesh_shader too (metal_runtime_mesh_compute.hpp: compute shaders and a draw with indices).
The picture must be the same to the bit, also with a full arena behind which nothing may be written, and with vertices read by
address where the hardware can fetch them; with less memory than it takes, parts of it may be missing. Cases for what is only
hard that way: vertices without anything for a primitive or without any varying, whole numbers, layers, viewports, numbers of
primitives and culled ones, clip distances, and hundreds of threadgroups that draw over one another.

Needs g++, libvulkan-dev and mesa-vulkan-drivers in WSL; without them the functions are only translated and validated.

    python tests/test_shaders/mesh_exec_test.py [part of a test's name]
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "tools"))
import run_air_corpus as corpus  # noqa: E402
import toolchain  # noqa: E402
from local_ptr_phi_contract_test import PRELUDE, wrap_bitcode  # noqa: E402

SIZE = 64
RUNTIME = HERE.parents[1] / "runtime"

DECLS = r'''
declare void @air.set_index_mesh(ptr addrspace(7), i32, i8)
declare void @air.set_position_mesh(ptr addrspace(7), i32, <4 x float>)
declare void @air.set_point_size_mesh(ptr addrspace(7), i32, float)
declare void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7), i32, i32, <4 x float>)
declare void @air.set_vertex_data_mesh.f32(ptr addrspace(7), i32, i32, float)
declare void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7), i32, i32, <4 x float>)
declare void @air.set_primitive_data_mesh.i32(ptr addrspace(7), i32, i32, i32)
declare void @air.set_vertex_data_mesh.i32(ptr addrspace(7), i32, i32, i32)
declare void @air.set_clip_distance_mesh(ptr addrspace(7), i32, i32, float)
declare void @air.set_render_target_array_index_mesh(ptr addrspace(7), i32, i32)
declare void @air.set_viewport_array_index_mesh(ptr addrspace(7), i32, i32)
declare void @air.set_primitive_id_mesh(ptr addrspace(7), i32, i32)
declare void @air.set_primitive_culled_mesh(ptr addrspace(7), i32, i1)
declare void @air.set_primitive_count_mesh(ptr addrspace(7), i32)
declare void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3), <3 x i32>)
declare void @air.wg.barrier(i32, i32)
declare i32 @air.min.u.i32(i32, i32)
declare i32 @air.simd_or.u.i32(i32)
declare i32 @air.simd_sum.u.i32(i32)
declare i32 @air.simd_min.u.i32(i32)
declare i32 @air.simd_max.u.i32(i32)
declare i32 @air.simd_prefix_exclusive_sum.u.i32(i32)
declare i32 @air.simd_broadcast_first.u.i32(i32)
declare i32 @air.simd_shuffle.u.i32(i32, i16)
declare i64 @air.simd_ballot.i64(i1)
declare i32 @air.simd_ballot.i32(i1)
'''


def mesh_module(body, params, fields, prims, verts_max, prims_max, topology, extra="", defs=""):
    """`params`: (type, metadata after the number) of everything but the mesh, which is %m, the last. fields / prims:
    metadata of the outputs."""
    names = [f"{t} %p{i}" for i, (t, _) in enumerate(params)] + ["ptr addrspace(7) %m"]
    n = len(params)
    md = [f"!{10 + i} = !{{i32 {i}, {m}}}" for i, (_, m) in enumerate(params)]
    fl = [f"!{40 + i} = !{{{f}}}" for i, f in enumerate(fields)] + [f"!{60 + i} = !{{{f}}}" for i, f in enumerate(prims)]
    return PRELUDE + defs + DECLS + f"\ndefine void @k({', '.join(names)}) {{\nentry:\n{body}\n}}\n{extra}\n" + "\n".join(
        ["!air.mesh = !{!0}", "!0 = !{ptr @k, !1, !2}", "!1 = !{}",
         "!2 = !{" + ", ".join(f"!{10 + i}" for i in range(n + 1)) + "}", *md,
         f'!{10 + n} = !{{i32 {n}, !"air.mesh", !30, !"air.arg_type_name", !"mesh", !"air.arg_name", !"m"}}',
         f'!30 = !{{!"air.mesh_type_info", !31, !32, i32 {verts_max}, i32 {prims_max}, !"air.{topology}"}}',
         "!31 = !{" + ", ".join(f"!{40 + i}" for i in range(len(fields))) + "}",
         "!32 = !{" + ", ".join(f"!{60 + i}" for i in range(len(prims))) + "}", *fl]) + "\n"


def object_module(body, params, extra="", defs=""):
    names = [f"{t} %p{i}" for i, (t, _) in enumerate(params)] + ["ptr addrspace(3) %g"]
    n = len(params)
    md = [f"!{10 + i} = !{{i32 {i}, {m}}}" for i, (_, m) in enumerate(params)]
    return PRELUDE + defs + DECLS + f"\ndefine void @k({', '.join(names)}) {{\nentry:\n{body}\n}}\n{extra}\n" + "\n".join(
        ["!air.object = !{!0}", "!0 = !{ptr @k, !1, !2}", "!1 = !{}",
         "!2 = !{" + ", ".join(f"!{10 + i}" for i in range(n + 1)) + "}", *md,
         f'!{10 + n} = !{{i32 {n}, !"air.mesh_grid_properties", !"air.arg_type_name", !"mesh_grid_properties", !"air.arg_name", !"g"}}'
         ]) + "\n"


def value(semantic, kind="uint"):
    return f'!"air.{semantic}", !"air.arg_type_name", !"{kind}", !"air.arg_name", !"{semantic}"'


def buffer(index, space=1, size=4, kind="uint", access="read_write"):
    return (f'!"air.buffer", !"air.location_index", i32 {index}, i32 1, !"air.{access}", !"air.address_space", i32 {space}, '
            f'!"air.arg_type_size", i32 {size}, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"{kind}", !"air.arg_name", !"b"')


def payload(size):
    return (f'!"air.payload", !"air.arg_type_size", i32 {size}, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"P", '
            '!"air.arg_name", !"payload"')


POSITION = '!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"'
POINT = '!"air.point_size", !"air.arg_type_name", !"float", !"air.arg_name", !"size"'


def data(primitive, index, name, kind="float4"):
    which = "primitive" if primitive else "vertex"
    return f'!"air.mesh_{which}_data", i32 {index}, !"user({name})", !"air.arg_type_name", !"{kind}", !"air.arg_name", !"{name}"'


# The picture is (colour of the vertices, number of the primitive); the fragment function has its inputs in another order than
# the mesh functions have their outputs.
FRAGMENT = PRELUDE + r'''
define <4 x float> @f(i32 %id, <4 x float> %c, <4 x float> %q) {
  %n = uitofp i32 %id to float
  %x = extractelement <4 x float> %c, i64 0
  %y = extractelement <4 x float> %c, i64 1
  %z = extractelement <4 x float> %q, i64 2
  %a = insertelement <4 x float> undef, float %x, i64 0
  %b = insertelement <4 x float> %a, float %y, i64 1
  %d = insertelement <4 x float> %b, float %z, i64 2
  %e = insertelement <4 x float> %d, float %n, i64 3
  ret <4 x float> %e
}
!air.fragment = !{!0}
!0 = !{ptr @f, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!3 = !{!4, !5, !6}
!4 = !{i32 0, !"air.fragment_input", !"user(id)", !"air.flat", !"air.arg_type_name", !"uint", !"air.arg_name", !"id"}
!5 = !{i32 1, !"air.fragment_input", !"user(colour)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"colour"}
!6 = !{i32 2, !"air.fragment_input", !"user(quad)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"quad"}
'''
FIELDS = [POSITION, data(False, 0, "colour")]
PRIMS = [data(True, 0, "quad"), data(True, 1, "id", "uint")]


def small_fragment(body, inputs):
    """`inputs`: (type, metadata after the number); they are %p0 and on, the result is what `body` returns."""
    return PRELUDE + f"\ndefine <4 x float> @f({', '.join(f'{t} %p{i}' for i, (t, _) in enumerate(inputs))}) {{\n{body}\n}}\n" + "\n".join(
        ["!air.fragment = !{!0}", "!0 = !{ptr @f, !1, !3}", "!1 = !{!2}", '!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}',
         "!3 = !{" + ", ".join(f"!{4 + i}" for i in range(len(inputs))) + "}", *(f"!{4 + i} = !{{i32 {i}, {m}}}" for i, (_, m) in enumerate(inputs))]) + "\n"


COLOUR_IN = ("<4 x float>", '!"air.fragment_input", !"user(colour)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", '
             '!"air.arg_name", !"colour"')
NUMBER_IN = ("i32", '!"air.fragment_input", !"user(number)", !"air.flat", !"air.arg_type_name", !"uint", !"air.arg_name", !"number"')
PRIMITIVE_ID_IN = ("i32", '!"air.primitive_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"id"')
FRAGMENT_COLOUR = small_fragment("  ret <4 x float> %p0", [COLOUR_IN])
FRAGMENT_NOTHING = small_fragment("  ret <4 x float> <float 1.0, float 2.0, float 3.0, float 4.0>", [])
WITH_NUMBER = "  %n = uitofp i32 %p0 to float\n  %r = insertelement <4 x float> %p1, float %n, i64 3\n  ret <4 x float> %r"


def without(text, call):
    """`text` with its calls of air.set_`call` left out."""
    left = "\n".join(line for line in text.split("\n") if f"@air.set_{call}" not in line)
    assert left != text
    return left

# Vertex %t of the four of a quad on cell %cell of 4 x 4 cells of 16 pixels: corner (t & 1, t >> 1). Colour (cell + 1, t / 2).
QUAD_VERTEX = r'''
  %tx = and i32 %t, 1
  %ty = lshr i32 %t, 1
  %cx = and i32 %cell, 3
  %cy = lshr i32 %cell, 2
  %ix = add i32 %cx, %tx
  %iy = add i32 %cy, %ty
  %fx = uitofp i32 %ix to float
  %fy = uitofp i32 %iy to float
  %hx = fmul float %fx, 5.000000e-01
  %hy = fmul float %fy, 5.000000e-01
  %px = fadd float %hx, -1.000000e+00
  %py = fadd float %hy, -1.000000e+00
  %v0 = insertelement <4 x float> <float 0.0, float 0.0, float 5.000000e-01, float 1.000000e+00>, float %px, i64 0
  %v1 = insertelement <4 x float> %v0, float %py, i64 1
  %cell1 = add i32 %cell, 1
  %fcell = uitofp i32 %cell1 to float
  %fty = uitofp i32 %ty to float
  %c0 = insertelement <4 x float> zeroinitializer, float %fcell, i64 0
  %c1 = insertelement <4 x float> %c0, float %fty, i64 1
'''
# Its two triangles, (0 1 2) and (1 2 3), three indices from each of threads 0 and 1, and what the primitives carry.
QUAD_PRIMITIVE = r'''
  %i0 = mul i32 %t, 3
  %i1 = add i32 %i0, 1
  %i2 = add i32 %i0, 2
  %t8 = trunc i32 %t to i8
  %t81 = add i8 %t8, 1
  %t82 = add i8 %t8, 2
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i0, i8 %t8)
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i1, i8 %t81)
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i2, i8 %t82)
  %q = insertelement <4 x float> zeroinitializer, float %fcell, i64 2
  call void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %t, <4 x float> %q)
  %number = add i32 %t, 10
  call void @air.set_primitive_data_mesh.i32(ptr addrspace(7) %m, i32 1, i32 %t, i32 %number)
'''
QUAD_OUT = r'''
  call void @air.set_position_mesh(ptr addrspace(7) %m, i32 %t, <4 x float> %v1)
  call void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %t, <4 x float> %c1)
  %first2 = icmp ult i32 %t, 2
  br i1 %first2, label %prim, label %merge
prim:
''' + QUAD_PRIMITIVE + "  br label %merge\nmerge:\n"
COUNT_FIRST = r'''
  %one = icmp eq i32 %t, 0
  br i1 %one, label %count, label %counted
count:
  call void @air.set_primitive_count_mesh(ptr addrspace(7) %m, i32 COUNT)
  br label %counted
counted:
'''
# A quad on %cell from the first four of more threads.
QUAD_OF_FOUR = QUAD_VERTEX + r'''
  %first4 = icmp ult i32 %t, 4
  br i1 %first4, label %vert, label %drawn
vert:
''' + QUAD_OUT.replace("%merge", "%vdone").replace("merge:", "vdone:") + "  br label %drawn\ndrawn:\n  ret void"
T, TG = ("i32", value("thread_index_in_threadgroup")), ("i32", value("threadgroup_position_in_grid"))
GROUP_CELL = "  %t = add i32 %p0, 0\n  %cell = add i32 %p1, 0\n"


def quad(cells, second=True, colour=None):
    """Pixels of quads on these cells. The diagonal from (1, 0) to (0, 1) belongs to one of the triangles: not looked at."""
    want = {}
    for cell in cells:
        for y in range(16):
            for x in range(16):
                at = ((cell >> 2) * 16 + y) * SIZE + (cell & 3) * 16 + x
                if x + y == 15:
                    want[at] = None
                    continue
                upper = x + y < 15
                if upper or second:
                    want[at] = ((colour or {}).get(cell, cell + 1), (y + 0.5) / 16, (colour or {}).get(cell, cell + 1), 10 if upper else 11)
    return want


def plain(cells, second=True, w=lambda cell, primitive: 0, colour=None):
    """The same quads for a fragment function that gives back the colour, and `w` in its last place."""
    return {at: p and (p[0], p[1], 0, w(at % SIZE // 16 + at // SIZE // 16 * 4, p[3] - 10)) for at, p in quad(cells, second, colour).items()}


class Case:
    def __init__(self, name, mesh, want, obj=None, fragment=FRAGMENT, args=(), mem=b"", want_mem=None, linked=None, threads=False,
                 most=(), not_in_passes="", no_waiting=False, over_another=False, driver_fails=False, runtime=None, large=False):
        self.name, self.mesh, self.want, self.obj, self.fragment, self.args = name, mesh, want, obj, fragment, list(args)
        self.mem, self.want_mem, self.linked, self.threads = mem, want_mem, linked, threads
        self.most = most  # threads a threadgroup is cut down to; the function must take each of them
        self.not_in_passes = not_in_passes  # why it must not be
        self.no_waiting = no_waiting  # its translation has neither a barrier nor threadgroup memory
        self.over_another = over_another  # threadgroups draw over others: without one, what is below it is seen
        self.driver_fails = driver_fails  # Mesa's software driver does not compile it for the extension: only as compute shaders
        self.runtime = runtime  # arguments of mesh_runtime.cpp, which draws it with the runtime's own part
        self.large = large  # payload and threadgroup memory together are more than 32 KB


def cases():
    out = []
    quad_mesh = lambda count: mesh_module(GROUP_CELL + COUNT_FIRST.replace("COUNT", str(count)) + QUAD_VERTEX + QUAD_OUT + "  ret void",
                                          [T, TG], FIELDS, PRIMS, 4, 2, "triangle")
    out.append(Case("quads", quad_mesh(2), quad(range(5)), args=["msize=4,1,1", "groups=5,1,1"]))
    out.append(Case("from a buffer", quad_mesh(2), quad(range(3)), args=["msize=4,1,1", "groups=3,1,1", "indirect=1"]))
    out.append(Case("one of two primitives", quad_mesh(1), quad(range(2), second=False), args=["msize=4,1,1", "groups=2,1,1"]))
    out.append(Case("count above the limit", quad_mesh(7), quad(range(2)), args=["msize=4,1,1", "groups=2,1,1"]))
    # The count from the last thread, after its outputs, and only one of the two primitives counted.
    late = GROUP_CELL + QUAD_VERTEX + QUAD_OUT + r'''
  %last = icmp eq i32 %t, 3
  br i1 %last, label %count, label %counted
count:
  call void @air.set_primitive_count_mesh(ptr addrspace(7) %m, i32 1)
  br label %counted
counted:
  ret void'''
    out.append(Case("counted at the end", mesh_module(late, [T, TG], FIELDS, PRIMS, 4, 2, "triangle"), quad(range(3), second=False),
                    args=["msize=4,1,1", "groups=3,1,1"]))
    # One thread for each vertex and the triangle that begins there (an empty one for every other vertex), and the count from
    # thread 0 at the very end: the form Metal Shader Converter gives a domain shader. 8 x 4 threads, 8 quads a threadgroup.
    # Which quad comes from the thread's two positions, which corner from its index.
    strip = r'''
  %lx = extractelement <3 x i32> %p2, i64 0
  %ly = extractelement <3 x i32> %p2, i64 1
  %gx = extractelement <3 x i32> %p3, i64 0
  %gy = extractelement <3 x i32> %p3, i64 1
  %sx = extractelement <3 x i32> %p4, i64 0
  %row = mul i32 %ly, %sx
  %i = add i32 %row, %lx
  %off = sub i32 %gx, %lx
  %group = udiv i32 %off, %sx
  %wrong = sub i32 %gy, %ly
  %low = and i32 %p0, 3
  %low6 = zext i32 %low to i64
  %cp = getelementptr inbounds [4 x i32], ptr addrspace(2) @corner, i64 0, i64 %low6
  %t = load i32, ptr addrspace(2) %cp, align 4
  %q4 = lshr i32 %i, 2
  %g8 = shl i32 %group, 3
  %near = add i32 %g8, %q4
  %cell = add i32 %near, %wrong
''' + QUAD_VERTEX + r'''
  call void @air.set_position_mesh(ptr addrspace(7) %m, i32 %p0, <4 x float> %v1)
  call void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %p0, <4 x float> %c1)
  %begins = icmp ult i32 %t, 2
  %a0 = trunc i32 %p0 to i8
  %a1 = add i8 %a0, 1
  %a2 = add i8 %a0, 2
  %b0 = select i1 %begins, i8 %a0, i8 0
  %b1 = select i1 %begins, i8 %a1, i8 0
  %b2 = select i1 %begins, i8 %a2, i8 0
  %i0 = mul i32 %p0, 3
  %i1 = add i32 %i0, 1
  %i2 = add i32 %i0, 2
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i0, i8 %b0)
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i1, i8 %b1)
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i2, i8 %b2)
  %q = insertelement <4 x float> zeroinitializer, float %fcell, i64 2
  call void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %p0, <4 x float> %q)
  %number = add i32 %t, 10
  call void @air.set_primitive_data_mesh.i32(ptr addrspace(7) %m, i32 1, i32 %p0, i32 %number)
  %z = icmp eq i32 %p0, 0
  br i1 %z, label %count, label %end
count:
  call void @air.set_primitive_count_mesh(ptr addrspace(7) %m, i32 32)
  br label %end
end:
  ret void'''
    where = [T, TG] + [("<3 x i32>", value(v, "uint3")) for v in
                       ("thread_position_in_threadgroup", "thread_position_in_grid", "threads_per_threadgroup")]
    corner = "@corner = internal unnamed_addr addrspace(2) constant [4 x i32] [i32 0, i32 1, i32 2, i32 3], align 4\n"  # a table
    out.append(Case("a thread for each vertex", mesh_module(strip, where, FIELDS, PRIMS, 32, 32, "triangle", defs=corner), quad(range(16)),
                    args=["msize=8,4,1", "groups=2,1,1"], most=(16, 31, 12, 4)))
    # The same, and each thread has two materials that the threads of a SIMD-group go through together, the least first: who has
    # the least takes its turn, in which all must have the same. A thread that is not at work itself would draw nothing.
    turns = r'''
  br label %begin
begin:
  %c7 = mul i32 %cell, 7
  %ma = urem i32 %c7, 5
  %mb = urem i32 %cell, 3
  %bit = shl i32 1, %p5
  %bal = call i32 @air.simd_ballot.i32(i1 true)
  %here = and i32 %bit, %bal
  %in = icmp ne i32 %here, 0
  br i1 %in, label %turn, label %over
turn:
  %a = phi i32 [ %ma, %begin ], [ %now_a, %next ]
  %b = phi i32 [ %mb, %begin ], [ %now_b, %next ]
  %sum = phi i32 [ 0, %begin ], [ %sum2, %next ]
  %less = icmp ult i32 %a, %b
  %least = select i1 %less, i32 %a, i32 %b
  %all = call i32 @air.simd_min.u.i32(i32 %least)
  %mine = icmp eq i32 %least, %all
  br i1 %mine, label %do, label %next
do:
  %high = call i32 @air.simd_max.u.i32(i32 %least)
  %same = icmp eq i32 %high, %all
  %mark = shl i32 1, %least
  %add = select i1 %same, i32 %mark, i32 1000
  %sum_do = add i32 %sum, %add
  %isa = icmp eq i32 %a, %least
  %left_a = select i1 %isa, i32 -1, i32 %a
  %isb = icmp eq i32 %b, %least
  %left_b = select i1 %isb, i32 -1, i32 %b
  br label %next
next:
  %now_a = phi i32 [ %a, %turn ], [ %left_a, %do ]
  %now_b = phi i32 [ %b, %turn ], [ %left_b, %do ]
  %sum2 = phi i32 [ %sum, %turn ], [ %sum_do, %do ]
  %left = and i32 %now_a, %now_b
  %done = icmp eq i32 %left, -1
  br i1 %done, label %over, label %turn
over:
  %total = phi i32 [ 77, %begin ], [ %sum2, %next ]
  %ea = shl i32 1, %ma
  %eb = shl i32 1, %mb
  %both = or i32 %ea, %eb
  %err = sub i32 %total, %both
  %plus = add i32 %err, 1
'''
    by_material = strip.replace(QUAD_VERTEX, turns + QUAD_VERTEX.replace("%cell1 = add i32 %cell, 1", "%cell1 = add i32 %cell, %plus"))
    assert by_material.count("%plus") == 2
    out.append(Case("a thread for each vertex, by material",
                    mesh_module(by_material, where + [("i32", value("thread_index_in_simdgroup"))], FIELDS, PRIMS, 32, 32, "triangle", defs=corner),
                    quad(range(16)), args=["msize=8,4,1", "groups=2,1,1"], most=(16, 31, 12, 4)))
    # The number of vertices in a buffer, and only the threads below it at work: a vertex for each, and the triangle that ends
    # there. Thread 0 says at the end how many there are in its threadgroup, which is known from the start: the second
    # threadgroup announces 12 vertices and triangles, not the limits.
    left = r'''
  %all = load i32, ptr addrspace(2) %p2, align 4
  %sp = getelementptr inbounds i32, ptr addrspace(2) %p2, i64 1
  %stride = load i32, ptr addrspace(2) %sp, align 4
  %base = mul i32 %p1, %stride
  %i = add i32 %base, %p0
  %work = icmp ugt i32 %all, %i
  br i1 %work, label %draw, label %drawn
draw:
  %t = and i32 %i, 3
  %cell = lshr i32 %i, 2
''' + QUAD_VERTEX + r'''
  call void @air.set_position_mesh(ptr addrspace(7) %m, i32 %p0, <4 x float> %v1)
  call void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %p0, <4 x float> %c1)
  %ends = icmp ugt i32 %t, 1
  %a2 = trunc i32 %p0 to i8
  %a0 = add i8 %a2, -2
  %a1 = add i8 %a2, -1
  %b0 = select i1 %ends, i8 %a0, i8 0
  %b1 = select i1 %ends, i8 %a1, i8 0
  %b2 = select i1 %ends, i8 %a2, i8 0
  %i0 = mul i32 %p0, 3
  %i1 = add i32 %i0, 1
  %i2 = add i32 %i0, 2
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i0, i8 %b0)
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i1, i8 %b1)
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i2, i8 %b2)
  %q = insertelement <4 x float> zeroinitializer, float %fcell, i64 2
  call void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %p0, <4 x float> %q)
  %number = add i32 %t, 8
  call void @air.set_primitive_data_mesh.i32(ptr addrspace(7) %m, i32 1, i32 %p0, i32 %number)
  br label %drawn
drawn:
  %z = icmp eq i32 %p0, 0
  br i1 %z, label %count, label %end
count:
  %rest = sub i32 %all, %i
  %n = call i32 @air.min.u.i32(i32 %rest, i32 32)
  call void @air.set_primitive_count_mesh(ptr addrspace(7) %m, i32 %n)
  br label %end
end:
  ret void'''
    numbers = ("ptr addrspace(2)", buffer(0, space=2, access="read"))
    for name, text, cells, quiet in (
            ("counted ahead", left, 11, True),
            # The indices from different places: gathered, but still announced ahead.
            ("counted ahead, indices apart", left.replace("  %i2 = add i32 %i0, 2\n", "  %i2 = add i32 %i0, 2\n  br label %more\nmore:\n"), 11, True),
            ("counted ahead, corners by another number", left.replace("%i0 = mul i32 %p0, 3", "%twin = add i32 %p0, 0\n  %i0 = mul i32 %twin, 3"), 11, False),
            # A thread is at work by another number than the count's: all vertices are announced.
            ("counted ahead, at work by another number", left.replace("%work = icmp ugt i32 %all, %i\n", "%j = add i32 %i, 0\n  %work = icmp ugt i32 %all, %j\n"), 11, False)):
        out.append(Case(name, mesh_module(text, [T, TG, numbers], FIELDS, PRIMS, 32, 32, "triangle"), quad(range(cells)),
                        args=["msize=32,1,1", "groups=2,1,1", "mbuf=0"], mem=struct.pack("<2I", 44, 32) + bytes(248), most=(16, 31, 12, 4),
                        no_waiting=quiet))
    # A thread that asks which SIMD-group it is in: in passes the answers would come round again, so it is left whole.
    numbered = strip.replace("  %cell = add i32 %near, %wrong\n", "  %none = mul i32 %p5, 0\n  %near1 = add i32 %near, %none\n  %cell = add i32 %near1, %wrong\n")
    assert numbered != strip
    out.append(Case("a thread for each vertex, by SIMD-group",
                    mesh_module(numbered, where + [("i32", value("simdgroup_index_in_threadgroup"))], FIELDS, PRIMS, 32, 32, "triangle", defs=corner),
                    quad(range(16)), args=["msize=8,4,1", "groups=2,1,1"], not_in_passes="it asks which SIMD-group it is in"))
    # An early way out that draws nothing (odd threadgroups).
    early = GROUP_CELL + r'''
  %odd = and i32 %cell, 1
  %skip = icmp ne i32 %odd, 0
  br i1 %skip, label %none, label %go
none:
  %z = icmp eq i32 %t, 0
  br i1 %z, label %zero, label %leave
zero:
  call void @air.set_primitive_count_mesh(ptr addrspace(7) %m, i32 0)
  br label %leave
leave:
  ret void
go:''' + COUNT_FIRST.replace("COUNT", "2") + QUAD_VERTEX + QUAD_OUT + "  ret void"
    out.append(Case("early return", mesh_module(early, [T, TG], FIELDS, PRIMS, 4, 2, "triangle"), quad([0, 2, 4]),
                    args=["msize=4,1,1", "groups=5,1,1"]))

    # The same without a count, straight to the common end.
    skip = GROUP_CELL + r'''
  %odd = and i32 %cell, 1
  %skip = icmp ne i32 %odd, 0
  br i1 %skip, label %end, label %go
go:''' + COUNT_FIRST.replace("COUNT", "2") + QUAD_VERTEX + QUAD_OUT + "  br label %end\nend:\n  ret void"
    out.append(Case("early way to the common end", mesh_module(skip, [T, TG], FIELDS, PRIMS, 4, 2, "triangle"), quad([0, 2, 4]),
                    args=["msize=4,1,1", "groups=5,1,1"]))

    # Object function: 8 threads copy 8 words of its buffer to [[threadgroup(0)]], then thread 0 writes the payload
    # {i32 n, [8 x i8] cells, <4 x float> unused, i16 bias} and starts n mesh threadgroups; each draws on cells[own number].
    pay = "%P = type { i32, [8 x i8], <4 x float>, i16 }\n"
    obj = object_module(r'''
  %w = zext i32 %p3 to i64
  %src = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 %w
  %x = load i32, ptr addrspace(2) %src, align 4
  %dst = getelementptr inbounds i32, ptr addrspace(3) %p2, i64 %w
  store i32 %x, ptr addrspace(3) %dst, align 4
  call void @air.wg.barrier(i32 2, i32 1)
  ; every thread writes the byte of its neighbour's word
  %nb = xor i64 %w, 7
  %nsrc = getelementptr inbounds i32, ptr addrspace(3) %p2, i64 %nb
  %nx = load i32, ptr addrspace(3) %nsrc, align 4
  %nx8 = trunc i32 %nx to i8
  %cells = getelementptr inbounds %P, ptr addrspace(6) %p0, i64 0, i32 1, i64 %nb
  store i8 %nx8, ptr addrspace(6) %cells, align 1
  %one = icmp eq i32 %p3, 0
  br i1 %one, label %first, label %done
first:
  %n = getelementptr inbounds %P, ptr addrspace(6) %p0, i64 0, i32 0
  store i32 6, ptr addrspace(6) %n, align 4
  %bias = getelementptr inbounds %P, ptr addrspace(6) %p0, i64 0, i32 3
  store i16 100, ptr addrspace(6) %bias, align 2
  call void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3) %g, <3 x i32> <i32 3, i32 2, i32 1>)
  br label %done
done:
  ret void''', [("ptr addrspace(6)", payload(48)), ("ptr addrspace(2)", buffer(0, 2, access="read")),
                ("ptr addrspace(3)", buffer(0, 3)), T], defs=pay)
    read = r'''
  %t = add i32 %p0, 0
  %gx = extractelement <3 x i32> %p1, i64 0
  %gy = extractelement <3 x i32> %p1, i64 1
  %gy3 = mul i32 %gy, 3
  %own = add i32 %gx, %gy3
  %own6 = zext i32 %own to i64
  %at = getelementptr inbounds %P, ptr addrspace(6) %p2, i64 0, i32 1, i64 %own6
  %cell8 = load i8, ptr addrspace(6) %at, align 1
  %cell = zext i8 %cell8 to i32
  %np = getelementptr inbounds %P, ptr addrspace(6) %p2, i64 0, i32 0
  %n = load i32, ptr addrspace(6) %np, align 4
  %bp = getelementptr inbounds %P, ptr addrspace(6) %p2, i64 0, i32 3
  %b16 = load i16, ptr addrspace(6) %bp, align 2
  %b32 = zext i16 %b16 to i32
  %extra = add i32 %b32, %n
''' + COUNT_FIRST.replace("COUNT", "2") + QUAD_VERTEX.replace("%cell1 = add i32 %cell, 1", "%cell1 = add i32 %cell, %extra") + QUAD_OUT + "  ret void"
    order = [9, 2, 14, 0, 7, 12, 3, 5]
    mesh = mesh_module(read, [T, ("<3 x i32>", value("threadgroup_position_in_grid", "uint3")),
                              ("ptr addrspace(6)", payload(48))], FIELDS, PRIMS, 4, 2, "triangle", defs=pay)
    out.append(Case("object function and payload", mesh, quad(order[:6], colour={c: c + 106 for c in range(16)}), obj=obj,
                    args=["osize=8,1,1", "msize=4,1,1", "groups=1,1,1", "tgmem=8", "obuf=256"],
                    mem=bytes(256) + struct.pack("<8I", *order)))
    # The grid set by a thread the others do not know, from its own number: kept in threadgroup memory until the end.
    grid = object_module(r'''
  %mine = icmp eq i32 %p1, 5
  br i1 %mine, label %set, label %done
set:
  %pp = getelementptr inbounds i32, ptr addrspace(6) %p0, i64 0
  store i32 8, ptr addrspace(6) %pp, align 4
  %v = insertelement <3 x i32> <i32 1, i32 1, i32 1>, i32 %p1, i64 0
  call void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3) %g, <3 x i32> %v)
  br label %done
done:
  ret void''', [("ptr addrspace(6)", payload(4)), T])
    from_first = "  %t = add i32 %p0, 0\n  %f = load i32, ptr addrspace(6) %p2, align 4\n  %cell = add i32 %p1, %f\n" + \
        COUNT_FIRST.replace("COUNT", "2") + QUAD_VERTEX + QUAD_OUT + "  ret void"
    out.append(Case("grid from the sixth thread", mesh_module(from_first, [T, TG, ("ptr addrspace(6)", payload(4))], FIELDS, PRIMS, 4, 2, "triangle"),
                    quad(range(8, 13)), obj=grid, args=["osize=8,1,1", "msize=4,1,1", "groups=1,1,1"]))

    # A function linked to the mesh function (as Metal Shader Converter's vertex and domain functions are).
    ref = r'''declare i32 @where.MTL_VISIBLE_FN_REF(ptr addrspace(1), i32) section "air.externally_defined"
!air.visible_function_references = !{!90}
!90 = !{!"air.visible_function_reference", ptr @where.MTL_VISIBLE_FN_REF, !"where"}'''
    call = "  %t = add i32 %p0, 0\n  %cell = call i32 @where.MTL_VISIBLE_FN_REF(ptr addrspace(1) %p2, i32 %p1)\n" + \
        COUNT_FIRST.replace("COUNT", "2") + QUAD_VERTEX + QUAD_OUT + "  ret void"
    where = PRELUDE + r'''
define i32 @where(ptr addrspace(1) %b, i32 %n) {
  %n6 = zext i32 %n to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %n6
  %v = load i32, ptr addrspace(1) %p, align 4
  ret i32 %v
}
!air.visible = !{!0}
!0 = !{ptr @where, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.arg_type_name", !"uint"}
!4 = !{i32 0, !"air.arg_type_name", !"ptr", !"air.arg_name", !"b"}
!5 = !{i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
'''
    out.append(Case("linked function", mesh_module(call, [T, TG, ("ptr addrspace(1)", buffer(0))], FIELDS, PRIMS, 4, 2, "triangle", extra=ref),
                    quad([11, 6, 1]), linked=where, args=["msize=4,1,1", "groups=3,1,1", "mbuf=512"],
                    mem=bytes(512) + struct.pack("<3I", 11, 6, 1)))

    # The same with a function of its own module behind it, which reads that module's constants and a function constant (no
    # value given: 0). What the module of the mesh function has under the same numbers is something else.
    parts = PRELUDE + r'''
@steps = internal unnamed_addr addrspace(2) constant [4 x i32] [i32 4, i32 8, i32 1, i32 13], align 4
@given_fc = internal unnamed_addr addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer"
define i32 @where(ptr addrspace(1) %b, i32 %n) {
  %v = call i32 @pick(ptr addrspace(1) %b, i32 %n)
  ret i32 %v
}
define internal i32 @pick(ptr addrspace(1) %b, i32 %n) noinline {
entry:
  %n6 = zext i32 %n to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %n6
  %v = load i32, ptr addrspace(1) %p, align 4
  %odd = icmp ugt i32 %v, 3
  br i1 %odd, label %far, label %near
near:
  %v6 = zext i32 %v to i64
  %q = getelementptr inbounds [4 x i32], ptr addrspace(2) @steps, i64 0, i64 %v6
  %w = load i32, ptr addrspace(2) %q, align 4
  br label %both
far:
  br label %both
both:
  %r = phi i32 [ %w, %near ], [ 6, %far ]
  %g = load i32, ptr addrspace(2) @given_fc, align 4
  %s = add i32 %r, %g
  ret i32 %s
}
!air.visible = !{!0}
!air.function_constants = !{!6}
!0 = !{ptr @where, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.arg_type_name", !"uint"}
!4 = !{i32 0, !"air.arg_type_name", !"ptr", !"air.arg_name", !"b"}
!5 = !{i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
!6 = !{ptr addrspace(2) @given_fc, !"uint", !"given_fc", i32 0, i1 true}
'''
    own = "@mine = internal unnamed_addr addrspace(2) constant [2 x i32] [i32 0, i32 0], align 4\n"
    call2 = call.replace("  %t = add i32 %p0, 0\n", r'''  %w0 = and i32 %p0, 1
  %w6 = zext i32 %w0 to i64
  %mp = getelementptr inbounds [2 x i32], ptr addrspace(2) @mine, i64 0, i64 %w6
  %zero = load i32, ptr addrspace(2) %mp, align 4
  %t = add i32 %p0, %zero
''')
    out.append(Case("linked function with parts of its own", mesh_module(call2, [T, TG, ("ptr addrspace(1)", buffer(0))], FIELDS, PRIMS, 4, 2,
                                                                         "triangle", extra=ref, defs=own),
                    quad([13, 4, 6, 1]), linked=parts, args=["msize=4,1,1", "groups=4,1,1", "mbuf=512"],
                    mem=bytes(512) + struct.pack("<4I", 3, 0, 9, 2)))

    # A local struct written by byte offsets (i16 at 4, bytes at 6 and 7, words at 8) and read as whole words, one of them by
    # an index only the GPU knows: cell = group + 3 + 1 + (group even ? group : 5).
    local = r'''
  %s = alloca %S, align 8
  %t = add i32 %p0, 0
  %g16 = trunc i32 %p1 to i16
  %b4 = getelementptr inbounds i8, ptr %s, i64 4
  %b6 = getelementptr inbounds i8, ptr %s, i64 6
  %b7 = getelementptr inbounds i8, ptr %s, i64 7
  %b8 = getelementptr inbounds i8, ptr %s, i64 8
  %b12 = getelementptr inbounds i8, ptr %s, i64 12
  store i32 -1, ptr %b4, align 4
  store i16 %g16, ptr %b4, align 4
  store i8 3, ptr %b6, align 2
  store i8 1, ptr %b7, align 1
  store i32 %p1, ptr %b8, align 8
  store i32 5, ptr %b12, align 4
  %word = load i32, ptr %b4, align 4
  %low = and i32 %word, 65535
  %mid = lshr i32 %word, 16
  %three = and i32 %mid, 255
  %one1 = lshr i32 %word, 24
  %odd = and i32 %p1, 1
  %odd6 = zext i32 %odd to i64
  %at = getelementptr inbounds [2 x i32], ptr %b8, i64 0, i64 %odd6
  %x = load i32, ptr %at, align 4
  %a = add i32 %low, %three
  %b = add i32 %a, %one1
  %cell = add i32 %b, %x
''' + COUNT_FIRST.replace("COUNT", "2") + QUAD_VERTEX + QUAD_OUT + "  ret void"
    out.append(Case("local struct by byte offsets", mesh_module(local, [T, TG], FIELDS, PRIMS, 4, 2, "triangle",
                                                                defs="%S = type { i32, i16, i8, i8, [2 x i32] }\n"),
                    quad([4, 10, 8, 12]), args=["msize=4,1,1", "groups=4,1,1"]))

    # drawMeshThreads of 10 x 3 threads with threadgroups of 4 x 2: 3 x 2 of them. Every thread
    # writes its own word; the threadgroups that are whole in x draw a quad (local y = 0 is there in both rows).
    count = r'''
  %x = extractelement <3 x i32> %p0, i64 0
  %y = extractelement <3 x i32> %p0, i64 1
  %y32 = shl i32 %y, 5
  %at = add i32 %y32, %x
  %at6 = zext i32 %at to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %p1, i64 %at6
  store i32 %at, ptr addrspace(1) %p, align 4
  %t = add i32 %p2, 0
  %gx = extractelement <3 x i32> %p3, i64 0
  %gy = extractelement <3 x i32> %p3, i64 1
  %gy4 = shl i32 %gy, 2
  %cell = add i32 %gx, %gy4
  %whole = icmp ult i32 %gx, 2
  %n = select i1 %whole, i32 2, i32 0
''' + COUNT_FIRST.replace("COUNT", "%n") + QUAD_OF_FOUR
    marks = [0xFFFFFFFF] * 128
    for y in range(3):
        for x in range(10):
            marks[y * 32 + x] = y * 32 + x
    out.append(Case("cut grid of threads", mesh_module(count, [("<3 x i32>", value("thread_position_in_grid", "uint3")), ("ptr addrspace(1)", buffer(0)),
                                                               T, ("<3 x i32>", value("threadgroup_position_in_grid", "uint3"))],
                                                       FIELDS, PRIMS, 4, 2, "triangle"), quad([0, 1, 4, 5]), threads=True,
                    args=["msize=4,2,1", "groups=3,2,1", "grid=10,3,1", "mbuf=0"], mem=b"\xFF" * 512, want_mem=struct.pack("<128I", *marks)))

    # Lines and points. Two horizontal lines, each from thread t and t + 2; points on (8 + 16 t, 8).
    line = r'''
  %t = add i32 %p0, 0
  call void @air.set_primitive_count_mesh(ptr addrspace(7) %m, i32 2)
  %row = and i32 %t, 1
  %end = lshr i32 %t, 1
  %fr = uitofp i32 %row to float
  %fe = uitofp i32 %end to float
  %x2 = fmul float %fe, 2.000000e+00
  %px = fadd float %x2, -1.000000e+00
  ; rows 8 and 24: y = (row * 16 + 8.5) / 32 - 1
  %y0 = fmul float %fr, 5.000000e-01
  %py = fadd float %y0, -7.343750e-01
  %v0 = insertelement <4 x float> <float 0.0, float 0.0, float 5.000000e-01, float 1.000000e+00>, float %px, i64 0
  %v1 = insertelement <4 x float> %v0, float %py, i64 1
  call void @air.set_position_mesh(ptr addrspace(7) %m, i32 %t, <4 x float> %v1)
  %c = insertelement <4 x float> <float 0.0, float 2.000000e+00, float 0.0, float 0.0>, float %fr, i64 0
  call void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %t, <4 x float> %c)
  ; index row * 2 + end = vertex t
  %r2 = shl i32 %row, 1
  %i = add i32 %r2, %end
  %t8 = trunc i32 %t to i8
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %i, i8 %t8)
  %first = icmp ult i32 %t, 2
  br i1 %first, label %prim, label %done
prim:
  call void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %t, <4 x float> <float 0.0, float 0.0, float 7.000000e+00, float 0.0>)
  call void @air.set_primitive_data_mesh.i32(ptr addrspace(7) %m, i32 1, i32 %t, i32 %t)
  br label %done
done:
  ret void'''
    want = {}
    for r in range(2):
        for x in range(1, SIZE - 1):
            want[(8 + 16 * r) * SIZE + x] = (r, 2, 7, r)
    for r in range(2):
        want[(8 + 16 * r) * SIZE] = want[(8 + 16 * r) * SIZE + SIZE - 1] = None
    out.append(Case("lines", mesh_module(line, [T], FIELDS, PRIMS, 4, 2, "line"), want, args=["msize=4,1,1"]))
    point = r'''
  %t = add i32 %p0, 0
  %ft = uitofp i32 %t to float
  %x0 = fmul float %ft, 5.000000e-01
  %px = fadd float %x0, -7.500000e-01
  %v1 = insertelement <4 x float> <float 0.0, float -7.500000e-01, float 5.000000e-01, float 1.000000e+00>, float %px, i64 0
  call void @air.set_position_mesh(ptr addrspace(7) %m, i32 %t, <4 x float> %v1)
  call void @air.set_point_size_mesh(ptr addrspace(7) %m, i32 %t, float 4.000000e+00)
  %c = insertelement <4 x float> <float 0.0, float 3.000000e+00, float 0.0, float 0.0>, float %ft, i64 0
  call void @air.set_vertex_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %t, <4 x float> %c)
  %t8 = trunc i32 %t to i8
  call void @air.set_index_mesh(ptr addrspace(7) %m, i32 %t, i8 %t8)
  call void @air.set_primitive_data_mesh.v4f32(ptr addrspace(7) %m, i32 0, i32 %t, <4 x float> <float 0.0, float 0.0, float 7.000000e+00, float 0.0>)
  call void @air.set_primitive_data_mesh.i32(ptr addrspace(7) %m, i32 1, i32 %t, i32 %t)
  LATE'''
    for name, late_part, shown in (("points", "call void @air.set_primitive_count_mesh(ptr addrspace(7) %m, i32 4)\n  ret void", 4),
                                   ("points counted at the end", COUNT_FIRST.replace("COUNT", "3").strip() + "\n  ret void", 3)):
        body = point.replace("LATE", late_part)
        if shown == 4:  # the count first
            first, rest = late_part.split("\n")
            body = "  " + first + point.replace("LATE", rest.strip())
        want = {(6 + y) * SIZE + 16 * t + 6 + x: (t, 3, 7, t) for t in range(shown) for y in range(4) for x in range(4)}
        out.append(Case(name, mesh_module(body, [T], [POSITION, POINT, data(False, 0, "colour")], PRIMS, 4, 4, "point"), want,
                        args=["msize=4,1,1"]))

    # SIMD-groups of 32 in a mesh function of 128 threads, whatever waves the driver runs it in.
    simd = r'''
  %t6 = zext i32 %p0 to i64
  %vsum = call i32 @air.simd_sum.u.i32(i32 %p0)
  %pre = call i32 @air.simd_prefix_exclusive_sum.u.i32(i32 1)
  %low = and i32 %p1, 31
  %bit = shl i32 1, %low
  %three = urem i32 %p1, 3
  %is3 = icmp eq i32 %three, 0
  %some = select i1 %is3, i32 %bit, i32 0
  %or = call i32 @air.simd_or.u.i32(i32 %some)
  %bal = call i64 @air.simd_ballot.i64(i1 %is3)
  %bal4 = trunc i64 %bal to i32
  %bf = call i32 @air.simd_broadcast_first.u.i32(i32 %p0)
  %lane16 = trunc i32 %p1 to i16
  %swap = xor i16 %lane16, 5
  %sh = call i32 @air.simd_shuffle.u.i32(i32 %p0, i16 %swap)
  %o0 = getelementptr inbounds [8 x i32], ptr addrspace(1) %p3, i64 %t6, i64 0
  %o1 = getelementptr inbounds [8 x i32], ptr addrspace(1) %p3, i64 %t6, i64 1
  %o2 = getelementptr inbounds [8 x i32], ptr addrspace(1) %p3, i64 %t6, i64 2
  %o3 = getelementptr inbounds [8 x i32], ptr addrspace(1) %p3, i64 %t6, i64 3
  %o4 = getelementptr inbounds [8 x i32], ptr addrspace(1) %p3, i64 %t6, i64 4
  %o5 = getelementptr inbounds [8 x i32], ptr addrspace(1) %p3, i64 %t6, i64 5
  %o6 = getelementptr inbounds [8 x i32], ptr addrspace(1) %p3, i64 %t6, i64 6
  %o7 = getelementptr inbounds [8 x i32], ptr addrspace(1) %p3, i64 %t6, i64 7
  store i32 %vsum, ptr addrspace(1) %o0, align 4
  store i32 %pre, ptr addrspace(1) %o1, align 4
  store i32 %or, ptr addrspace(1) %o2, align 4
  store i32 %bal4, ptr addrspace(1) %o3, align 4
  store i32 %bf, ptr addrspace(1) %o4, align 4
  store i32 %sh, ptr addrspace(1) %o5, align 4
  store i32 %p1, ptr addrspace(1) %o6, align 4
  store i32 %p2, ptr addrspace(1) %o7, align 4
  %t = add i32 %p0, 0
  %cell = add i32 3, 0
''' + COUNT_FIRST.replace("COUNT", "2") + QUAD_OF_FOUR
    words, threes = [], sum(1 << k for k in range(0, 32, 3))
    for t in range(128):
        g, lane = t >> 5, t & 31
        words += [sum(range(g * 32, g * 32 + 32)), lane, threes, threes, g * 32, g * 32 + (lane ^ 5), lane, g]
    out.append(Case("SIMD-groups", mesh_module(simd, [T, ("i32", value("thread_index_in_simdgroup")), ("i32", value("simdgroup_index_in_threadgroup")),
                                                      ("ptr addrspace(1)", buffer(0))], FIELDS, PRIMS, 4, 2, "triangle"), quad([3]),
                    args=["msize=128,1,1", "mbuf=0"], mem=b"\xFF" * 4096, want_mem=struct.pack("<1024I", *words)))

    # What a mesh function has besides colours: a quad for each threadgroup, two triangles.
    def quads(name, prims=(), fields=FIELDS, change=lambda text: text, more="", cells=5, **k):
        """`change`: of the text without what the primitives carry; `more`: calls for primitive %t, the threads 0 and 1."""
        text = without(QUAD_OUT, "primitive_data").replace("  br label %merge\n", more + "  br label %merge\n")
        body = GROUP_CELL + COUNT_FIRST.replace("COUNT", "2") + QUAD_VERTEX + change(text) + "  ret void"
        out.append(Case(name, mesh_module(body, [T, TG], list(fields), list(prims), 4, 2, "triangle"),
                        args=["msize=4,1,1", f"groups={cells},1,1", *k.pop("args", ())], **k))

    quads("vertices only", want=plain(range(5)), fragment=FRAGMENT_COLOUR, runtime=["overflow=100"])
    out.append(Case("nobody reads what the primitives carry", quad_mesh(2), plain(range(5)), fragment=FRAGMENT_COLOUR,
                    args=["msize=4,1,1", "groups=5,1,1"]))
    quads("position only", want={at: p and (1, 2, 3, 4) for at, p in quad(range(5)).items()}, fields=[POSITION], fragment=FRAGMENT_NOTHING,
          change=lambda text: without(text, "vertex_data"))
    # A whole number for each vertex, above what a float can hold: the first of a triangle gives it.
    number = "  %cell4 = shl i32 %cell, 2\n  %own = add i32 %cell4, %t\n  %big = add i32 %own, 1073741825\n"
    quads("whole numbers for the vertices", fields=[*FIELDS, data(False, 1, "number", "uint")],
          want=plain(range(5), w=lambda cell, primitive: cell * 4 + primitive),
          change=lambda text: number + "  call void @air.set_vertex_data_mesh.i32(ptr addrspace(7) %m, i32 1, i32 %t, i32 %big)\n" + text,
          fragment=small_fragment("  %least = sub i32 %p0, 1073741825\n" + WITH_NUMBER.replace("i32 %p0", "i32 %least"), [NUMBER_IN, COLOUR_IN]))

    def scalar(semantic, kind="uint"):
        return f'!"air.{semantic}", !"air.arg_type_name", !"{kind}", !"air.arg_name", !"{semantic}"'

    # Triangle 0 in layer 1, triangle 1 in layer 0 (of two), and the numbers their fragment function sees.
    in_layers = {}
    for at, p in plain(range(5), w=lambda cell, primitive: cell * 10 + primitive).items():
        for layer in range(2):
            in_layers[at + layer * SIZE * SIZE] = p and (p if p[3] % 10 == 1 - layer else (0, 0, 0, 0))
    ids = "  %cell10 = mul i32 %cell, 10\n  %pid = add i32 %cell10, %t\n  call void @air.set_primitive_id_mesh(ptr addrspace(7) %m, i32 %t, i32 %pid)\n"
    layer = "  %layer = sub i32 1, %t\n  call void @air.set_render_target_array_index_mesh(ptr addrspace(7) %m, i32 %t, i32 %layer)\n"
    quads("layers and numbers of primitives", [scalar("render_target_array_index"), scalar("primitive_id")], more=ids + layer, want=in_layers,
          fragment=small_fragment(WITH_NUMBER, [PRIMITIVE_ID_IN, COLOUR_IN]), args=["layers=2"])
    quads("numbers of primitives", [scalar("primitive_id")], more=ids, want=plain(range(5), w=lambda cell, primitive: cell * 10 + primitive),
          fragment=small_fragment(WITH_NUMBER, [PRIMITIVE_ID_IN, COLOUR_IN]))
    # Viewport 1 is the upper left quarter of the picture: there the quads of the odd cells are 8 pixels wide.
    in_quarter = {}
    for cell in range(4):
        side, x0 = (8, (cell & 3) * 8) if cell & 1 else (16, cell * 16)
        for y in range(side):
            for x in range(side):
                in_quarter[y * SIZE + x0 + x] = None if x + y == side - 1 else (cell + 1, (y + 0.5) / side, 0, 0)
    quads("viewports", [scalar("viewport_array_index")], cells=4, want=in_quarter, fragment=FRAGMENT_COLOUR, args=["viewports=2"],
          more="  %odd = and i32 %cell, 1\n  call void @air.set_viewport_array_index_mesh(ptr addrspace(7) %m, i32 %t, i32 %odd)\n", over_another=True)
    # The second triangle of every other quad is culled.
    half = plain([0, 2, 4])
    half.update(plain([1, 3], second=False))
    quads("culled primitives", [scalar("primitive_culled", "bool")], want=half, fragment=FRAGMENT_COLOUR, driver_fails=True,
          more="  %odd = and i32 %cell, %t\n  %cull = icmp ne i32 %odd, 0\n"
               "  call void @air.set_primitive_culled_mesh(ptr addrspace(7) %m, i32 %t, i1 %cull)\n")
    # The right half of every quad is clipped away by the second of two distances.
    quads("clip distances", want={at: p and (p if at % 16 < 8 else (0, 0, 0, 0)) for at, p in plain(range(5)).items()}, fragment=FRAGMENT_COLOUR,
          fields=[*FIELDS, '!"air.clip_distance", !"air.clip_distance_array_size", i32 2, !"air.arg_type_name", !"float", !"air.arg_name", !"clip"'],
          change=lambda text: "  %ftx = uitofp i32 %tx to float\n  %cd = fsub float 5.000000e-01, %ftx\n"
                              "  call void @air.set_clip_distance_mesh(ptr addrspace(7) %m, i32 0, i32 %t, float 1.000000e+00)\n"
                              "  call void @air.set_clip_distance_mesh(ptr addrspace(7) %m, i32 1, i32 %t, float %cd)\n" + text)

    # Many threadgroups that draw over one another, the last one is seen: 700 of a mesh function; and 300 of an object function
    # that start 0 to 3 each (some of those with none say so, others say nothing). The payload has 201 words, of which an
    # object threadgroup writes the first and one more, further behind from one to the next.
    tagged = COUNT_FIRST.replace("COUNT", "2") + QUAD_VERTEX.replace("%cell1 = add i32 %cell, 1", "%cell1 = add i32 %tag, 1") + \
        without(QUAD_OUT, "primitive_data") + "  ret void"

    def last_of(tags):
        """`tags`: (cell, number), in the order they are drawn in."""
        colour = {cell: tag + 1 for cell, tag in tags}
        return plain(sorted(colour), colour=colour)

    many = "  %t = add i32 %p0, 0\n  %tag = add i32 %p1, 0\n  %low = mul i32 %tag, 7\n  %cell = and i32 %low, 15\n" + tagged
    out.append(Case("many threadgroups", mesh_module(many, [T, TG], FIELDS, [], 4, 2, "triangle"), last_of((g * 7 & 15, g) for g in range(700)),
                    fragment=FRAGMENT_COLOUR, args=["msize=4,1,1", "groups=700,1,1"], over_another=True))
    starts = object_module(r'''
  %x = extractelement <3 x i32> %p1, i64 0
  %y = extractelement <3 x i32> %p1, i64 1
  %z = extractelement <3 x i32> %p1, i64 2
  %z10 = mul i32 %z, 10
  %yz = add i32 %y, %z10
  %yz10 = mul i32 %yz, 10
  %own = add i32 %x, %yz10
  %own7 = mul i32 %own, 7
  %own7s = lshr i32 %own7, 1
  %n = and i32 %own7s, 3
  store i32 %own, ptr addrspace(6) %p0, align 4
  %far = urem i32 %own, 200
  %far1 = add i32 %far, 1
  %far6 = zext i32 %far1 to i64
  %fp = getelementptr inbounds i32, ptr addrspace(6) %p0, i64 %far6
  %own3 = mul i32 %own, 3
  store i32 %own3, ptr addrspace(6) %fp, align 4
  %none = icmp eq i32 %n, 0
  %odd = and i32 %own, 1
  %even = icmp eq i32 %odd, 0
  %silent = and i1 %none, %even
  br i1 %silent, label %done, label %say
say:
  %v = insertelement <3 x i32> <i32 1, i32 1, i32 1>, i32 %n, i64 1
  call void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3) %g, <3 x i32> %v)
  br label %done
done:
  ret void''', [("ptr addrspace(6)", payload(804)), ("<3 x i32>", value("threadgroup_position_in_grid", "uint3"))])
    started = r'''
  %t = add i32 %p0, 0
  %k = extractelement <3 x i32> %p1, i64 1
  %g = load i32, ptr addrspace(6) %p2, align 4
  %far = urem i32 %g, 200
  %far1 = add i32 %far, 1
  %far6 = zext i32 %far1 to i64
  %fp = getelementptr inbounds i32, ptr addrspace(6) %p2, i64 %far6
  %three = load i32, ptr addrspace(6) %fp, align 4
  %g2 = udiv i32 %three, 3
  %g4 = shl i32 %g2, 2
  %tag = add i32 %g4, %k
  %gk = add i32 %g, %k
  %cell = and i32 %gk, 15
''' + tagged
    seen = last_of((g + k & 15, g * 4 + k) for g in range(300) for k in range(g * 7 // 2 & 3))
    mesh = mesh_module(started, [T, ("<3 x i32>", value("threadgroup_position_in_grid", "uint3")), ("ptr addrspace(6)", payload(804))],
                       FIELDS, [], 4, 2, "triangle")
    for name, more in (("many object threadgroups", ()), ("many object threadgroups, from a buffer", ("indirect=1",))):
        out.append(Case(name, mesh, seen, obj=starts, fragment=FRAGMENT_COLOUR, args=["osize=1,1,1", "msize=4,1,1", "groups=10,10,3", *more],
                        over_another=True, runtime=[]))
    # No mesh threadgroup at all, and no object threadgroup either.
    nothing = object_module('''
  store i32 5, ptr addrspace(6) %p0, align 4
  call void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3) %g, <3 x i32> <i32 3, i32 0, i32 1>)
  ret void''', [("ptr addrspace(6)", payload(804))])
    out.append(Case("nothing started", mesh, {}, obj=nothing, fragment=FRAGMENT_COLOUR, args=["osize=1,1,1", "msize=4,1,1", "groups=2,1,1"]))
    out.append(Case("no threadgroups in the buffer", mesh, {}, obj=starts, fragment=FRAGMENT_COLOUR,
                    args=["osize=1,1,1", "msize=4,1,1", "groups=4,0,1", "indirect=1"]))
    # A payload of 16 KB and 20 KB of threadgroup memory: together more than Turnip has for a compute shader. Each of 32 threads
    # writes a word far from the others' into the payload, reads its neighbour's behind a barrier and adds to one that all share.
    wide = object_module(r'''
  %x = extractelement <3 x i32> %p1, i64 0
  %own = add i32 %x, 1
  %i = mul i32 %p2, 127
  %at = zext i32 %i to i64
  %pp = getelementptr inbounds i32, ptr addrspace(6) %p0, i64 %at
  %k = mul i32 %p2, 5
  %v = add i32 %k, %own
  store i32 %v, ptr addrspace(6) %pp, align 4
  %tail = add i32 %p2, 4990
  %tail6 = zext i32 %tail to i64
  %tp = getelementptr inbounds i32, ptr addrspace(3) %p3, i64 %tail6
  store i32 %p2, ptr addrspace(3) %tp, align 4
  call void @air.wg.barrier(i32 18, i32 1)
  %nb = xor i32 %p2, 1
  %ni = mul i32 %nb, 127
  %nat = zext i32 %ni to i64
  %np = getelementptr inbounds i32, ptr addrspace(6) %p0, i64 %nat
  %nv = load i32, ptr addrspace(6) %np, align 4
  %ntail = add i32 %nb, 4990
  %ntail6 = zext i32 %ntail to i64
  %ntp = getelementptr inbounds i32, ptr addrspace(3) %p3, i64 %ntail6
  %nt = load i32, ptr addrspace(3) %ntp, align 4
  %nk = mul i32 %nt, 5
  %nw = add i32 %nk, %own
  %same = icmp eq i32 %nv, %nw
  %good = select i1 %same, i32 %nv, i32 -1
  %oi = add i32 %p2, 4060
  %oat = zext i32 %oi to i64
  %op = getelementptr inbounds i32, ptr addrspace(6) %p0, i64 %oat
  store i32 %good, ptr addrspace(6) %op, align 4
  %one = icmp eq i32 %p2, 31
  br i1 %one, label %say, label %done
say:
  call void @air.set_threadgroups_per_grid_mesh_properties(ptr addrspace(3) %g, <3 x i32> <i32 1, i32 3, i32 1>)
  br label %done
done:
  ret void''', [("ptr addrspace(6)", payload(16384)), ("<3 x i32>", value("threadgroup_position_in_grid", "uint3")), T, ("ptr addrspace(3)", buffer(0, 3))])
    # Mesh threadgroup k of object threadgroup g draws cell (g * 3 + k) & 15 with a number out of three words of the payload.
    told = r'''
  %t = add i32 %p0, 0
  %k = extractelement <3 x i32> %p1, i64 1
  %f = load i32, ptr addrspace(6) %p2, align 4
  %g = add i32 %f, -1
  %ki = mul i32 %k, 1270
  %k6 = zext i32 %ki to i64
  %kp = getelementptr inbounds i32, ptr addrspace(6) %p2, i64 %k6
  %kv = load i32, ptr addrspace(6) %kp, align 4
  %oi = add i32 %k, 4089
  %o6 = zext i32 %oi to i64
  %op = getelementptr inbounds i32, ptr addrspace(6) %p2, i64 %o6
  %ov = load i32, ptr addrspace(6) %op, align 4
  %two = mul i32 %ov, 1000
  %tag = add i32 %two, %kv
  %g3 = mul i32 %g, 3
  %gk = add i32 %g3, %k
  %cell = and i32 %gk, 15
''' + tagged
    seen = last_of((g * 3 + k & 15, ((29 + k ^ 1) * 5 + g + 1) * 1000 + k * 50 + g + 1) for g in range(40) for k in range(3))
    mesh = mesh_module(told, [T, ("<3 x i32>", value("threadgroup_position_in_grid", "uint3")), ("ptr addrspace(6)", payload(16384))],
                       FIELDS, [], 4, 2, "triangle")
    for name, more in (("payload and threadgroup memory over the limit", ()), ("the same from a buffer", ("indirect=1",))):
        out.append(Case(name, mesh, seen, obj=wide, fragment=FRAGMENT_COLOUR, args=["osize=32,1,1", "msize=4,1,1", "groups=40,1,1", "tgmem=5120", *more],
                        over_another=True, large=True))
    return out


def wsl(command: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=110)


def posix(path: Path) -> str:
    p = str(path).replace("\\", "/")
    return f"/mnt/{p[0].lower()}{p[2:]}" if p[1:2] == ":" else p


def main() -> int:
    tc = toolchain.find()
    llvm_as, val = tc.ndk_tool("llvm-as"), corpus.find_spirv_val()
    work = corpus.WORK / "mesh_exec"
    work.mkdir(parents=True, exist_ok=True)
    checker = str(corpus.build())
    icd = "VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json"
    exe = f"/tmp/machlator_mesh_exec_{zlib.crc32(str(HERE).encode()):08x}"  # one per tree
    built = shutil.which("wsl") and wsl(f"g++ -std=c++20 -O1 -w -I '{posix(RUNTIME)}' -o {exe} '{posix(HERE / 'mesh_exec.cpp')}' -ldl")
    if not built or built.returncode:
        print("no WSL with a compiler and Vulkan here: translated and validated only", built.stderr[:400] if built else "")
        exe = ""
    built = exe and wsl(f"g++ -std=c++20 -O1 -w -I '{posix(RUNTIME)}' -o {exe}_runtime '{posix(HERE / 'mesh_runtime.cpp')}' -lvulkan -pthread")
    if built and built.returncode:
        print("mesh_runtime.cpp is not built:", built.stderr[:2000])
        return 1
    part = sys.argv[1] if len(sys.argv) > 1 else ""

    def one(number, c):
        """(what to print, failures, drawn)"""
        d, lines, bad = work / f"{number:02d}", [], 0
        in_dir, out_dir, fitted = d / "in", d / "out", d / "fitted"
        for f in (in_dir, out_dir, fitted):
            f.mkdir(parents=True, exist_ok=True)
            for old in f.iterdir():
                old.unlink()

        def assemble(text, to):
            ll, bc = d / f"{to.name}.ll", d / f"{to.name}.bc"
            ll.write_text(text, encoding="utf-8")
            subprocess.run([str(llvm_as), str(ll), "-o", str(bc)], check=True)
            to.write_bytes(wrap_bitcode(bc.read_bytes()))

        assemble(c.mesh, in_dir / "0000_ms_k_ms_00.air.bc")
        assemble(c.fragment, in_dir / "0000_fs_f_fs_00.air.bc")
        if c.obj:
            assemble(c.obj, in_dir / "0000_os_k_os_00.air.bc")
        env = dict(os.environ)
        if c.linked:
            assemble(c.linked, d / "linked.air.bc")
            env["MLR_CORPUS_LINK"] = str(d / "linked.air.bc")
        if c.threads:
            env["MLR_CORPUS_MESH_THREADS"] = "1"
        res = subprocess.run([checker, str(in_dir), str(out_dir)], capture_output=True, text=True, env=env)
        failed = [line for line in res.stdout.splitlines() if "\tok" not in line]
        if failed or not res.stdout:
            return [f"{c.name}: not translated: {failed or res.stderr}"], 1, 0
        files = {"mesh": out_dir / "0000_ms_k_ms_00.spv", "fragment": out_dir / "0000_fs_f_fs_00.spv", "fitted": fitted,
                 "pixels": d / "pixels.bin", "mem": d / "mem.bin", "outmem": d / "outmem.bin"}
        if c.obj:
            files["object"] = out_dir / "0000_os_k_os_00.spv"
        (d / "mem.bin").write_bytes(c.mem)
        (d / "pixels.bin").unlink(missing_ok=True)
        draw = lambda *more: wsl(" ".join([icd, exe, *(f"'{k}={posix(v)}'" for k, v in files.items()), *c.args, *more])) if exe else None

        def invalid(folder):
            found = []
            for spv in folder.glob("*.spv"):
                chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
                if chk.returncode:
                    found.append(f"{c.name}: invalid SPIR-V ({spv.parent.name}/{spv.name}): {(chk.stderr or chk.stdout).strip()}")
            return found

        r = draw(*["compute=1"] * c.driver_fails)
        lines += invalid(out_dir) + invalid(fitted)
        bad += len(lines)
        words = struct.unpack(f"<{(out_dir / '0000_ms_k_ms_00.spv').stat().st_size // 4}I", (out_dir / "0000_ms_k_ms_00.spv").read_bytes())
        ops, i = set(), 5
        while i < len(words):
            ops.add((words[i] & 0xFFFF, words[i + 3] if words[i] & 0xFFFF == 59 else 0))
            i += words[i] >> 16
        if c.no_waiting and ((224, 0) in ops or (59, 4) in ops):
            lines.append(f"{c.name}: its threads wait for one another, or have threadgroup memory")
            bad += 1
        if r is None or r.returncode == 3:
            return lines + [f"{c.name}: translated and validated, not drawn: no software driver with mesh shaders"], bad, 0
        if r.returncode:
            return lines + [f"{c.name}: failed ({r.returncode}) {r.stderr.strip()}"], bad + 1, 0
        picture = (d / "pixels.bin").read_bytes()
        pixels = len(picture) // 16  # of all layers
        got = struct.unpack(f"<{pixels * 4}f", picture)
        wrong = []
        for at in range(pixels):
            want = c.want.get(at, (0, 0, 0, 0))
            have = got[at * 4:at * 4 + 4]
            if want is not None and any(abs(w - h) > 0.01 for w, h in zip(want, have)):
                wrong.append((at % SIZE, at // SIZE, tuple(round(h, 3) for h in have), want))
        text = f"{len(wrong)} pixels are wrong, first (x, y, have, want): {wrong[0]}" if wrong else ""
        waves = int(re.search(r"waves of (\d+)", r.stdout)[1])

        def wrong_memory():
            if c.want_mem is None or (c.name == "SIMD-groups" and waves < 32):
                return ""
            have = (d / "outmem.bin").read_bytes()
            words = [i // 4 for i in range(0, len(c.want_mem), 4) if have[i:i + 4] != c.want_mem[i:i + 4]]
            if not words:
                return ""
            i = words[0] * 4
            return (f" {len(words)} words of the buffer are wrong, first {words[0]}: {struct.unpack_from('<I', have, i)[0]:#x}, "
                    f"not {struct.unpack_from('<I', c.want_mem, i)[0]:#x}")

        if c.name == "SIMD-groups" and waves < 32:  # SIMD-groups are made of whole waves or parts of one, never of several
            lines.append(f"SIMD-groups: only the picture is checked here, the driver runs waves of {waves}")
        text += wrong_memory()
        # The same with fewer threads, each doing the work of several: the picture must not change by a bit.
        said = []
        threads = eval(next(a for a in c.args if a.startswith("msize="))[6:].replace(",", "*"))
        for most in () if c.driver_fails else c.most or [(threads + 1) // 2] * (threads > 1):
            (d / "pixels.bin").unlink(missing_ok=True)
            p = draw(f"most={most}")
            if p.returncode == 5 and not c.most:
                said.append(re.search("not in passes: .*", p.stdout)[0])
                if c.not_in_passes not in said[-1]:
                    text += f" {said[-1]}, and not: {c.not_in_passes}"
                continue
            chk = subprocess.run([str(val), "--target-env", "vulkan1.3", str(fitted / "mesh.spv")], capture_output=True, text=True)
            if p.returncode or chk.returncode or (d / "pixels.bin").read_bytes() != picture:
                text += f" with at most {most} threads: " + (p.stdout.splitlines()[0] if p.returncode == 5 else p.stderr or chk.stderr or "another picture").strip()
            else:
                said.append(re.search(r"\d+ passes of \d+ threads", p.stdout)[0])

        # Without the extension: as compute shaders. Once more in passes, then with less and less memory.
        def as_compute(*more):
            (d / "pixels.bin").unlink(missing_ok=True)
            for old in fitted.iterdir():
                old.unlink()
            p = draw("compute=1", *more)
            found = invalid(fitted)
            if p.returncode or found:
                said_last = (p.stdout.strip().splitlines() or [""])[-1] + " " + p.stderr
                return p, f" as compute{' ' if more else ''}{' '.join(more)}: " + (found or [said_last.strip()])[0] + f" ({p.returncode})"
            return p, ""

        p, problem = as_compute()
        if not problem:
            if (d / "pixels.bin").read_bytes() != picture:
                there = struct.unpack(f"<{pixels * 4}f", (d / "pixels.bin").read_bytes())
                other = [i for i in range(pixels) if there[i * 4:i * 4 + 4] != got[i * 4:i * 4 + 4]]
                i = other[0] if other else 0
                problem = (f" as compute: {len(other)} pixels are others, first {(i % SIZE, i // SIZE)}: {there[i * 4:i * 4 + 4]}, "
                           f"not {got[i * 4:i * 4 + 4]}") if other else ""  # -0.0 and 0.0
            problem += wrong_memory() and " as compute:" + wrong_memory()
            used = int(re.search(r"arena: (\d+) of", p.stdout)[1])
            said.append(re.search(r"as compute: .*", p.stdout)[0] + f", {used} bytes in all")
            if not problem and c.most:
                q, problem = as_compute(f"most={c.most[0]}")
                if not problem and (d / "pixels.bin").read_bytes() != picture:
                    problem = " as compute in passes: another picture"
            if not problem and "read by address" not in p.stdout:
                q, problem = as_compute("attributes=0")
                if not problem and ((d / "pixels.bin").read_bytes() != picture or "read by address" not in q.stdout):
                    problem = " as compute, read by address: another picture"
            if ("payload in the arena" in p.stdout) != c.large:
                problem += " as compute: the payload is not where it belongs"
            tries = [(used, [])]
            if not problem and c.obj and not c.large:  # and with the payload in the arena
                q, problem = as_compute("room=0")
                if not problem and "payload in the arena" in q.stdout:
                    if (d / "pixels.bin").read_bytes() != picture:
                        problem = " as compute, payload in the arena: another picture"
                    problem += wrong_memory() and " as compute, payload in the arena:" + wrong_memory()
                    tries.append((int(re.search(r"arena: (\d+) of", q.stdout)[1]), ["room=0"]))
                    said.append(f"payload in the arena: {tries[1][0]} bytes in all")
            for used, less, how in [(n, m, h) for n, h in tries for m in (n, n * 3 // 4 // 16 * 16, n // 2 // 16 * 16)[:3 if n > 256 else 1]]:  # else only the CPU's tables
                if problem:
                    break
                q, problem = as_compute(f"arena={less}", *how)
                if q.returncode == 4 and (how or c.large):  # the payloads' places alone are more: the runtime takes a larger arena
                    problem = ""
                    continue
                there = struct.unpack(f"<{pixels * 4}f", (d / "pixels.bin").read_bytes()) if not problem else got
                # Whole parts may be missing, and nothing else may be there.
                other = [i for i in range(pixels) if there[i * 4:i * 4 + 4] != got[i * 4:i * 4 + 4] and
                         (less == used or (any(there[i * 4:i * 4 + 4]) and not c.over_another))]
                if other:
                    problem = f" as compute with {less} bytes{' '.join(how)}: {len(other)} pixels are others"
        if not problem and c.runtime is not None:
            (d / "pixels.bin").write_bytes(picture)
            for more in [[], ["room=0"]][:2 if c.obj else 1]:
                p = wsl(" ".join([icd, exe + "_runtime", *(f"'{k}={posix(v)}'" for k, v in files.items()), *c.args, *c.runtime, *more]))
                said.append((p.stdout.strip().splitlines() or [p.stderr.strip()])[-1])
                if p.returncode:
                    problem += f" runtime part {more} ({p.returncode}): {said.pop()}"
        text += problem
        return lines + [f"{c.name}: {'WRONG ' + text if text else 'right'} | {'; '.join(said)}"], bad + bool(text), 1

    todo = [(number, c) for number, c in enumerate(cases()) if part in c.name]
    bad = ran = 0
    with ThreadPoolExecutor(min(6, os.cpu_count() or 1)) as pool:
        for lines, failures, drawn in pool.map(lambda t: one(*t), todo):
            print("\n".join(lines), flush=True)
            bad += failures
            ran += drawn
    print(f"mesh and object functions: {ran} drawn, " + (f"{bad} FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
