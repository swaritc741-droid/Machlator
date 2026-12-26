#!/usr/bin/env python3
"""Merged draws (runtime/graphics/metal/spirv_draw_merge.hpp, MACHLATOR_DRAW_MERGE) and occlusion marks (shaders/vis_mark_*.frag,
MACHLATOR_VIS_MARK):

  * six draws and the same six as the instances of one give the same picture to the bit, with a per-draw attribute, a layer
    of its own for each and additive blending; the rewritten shader passes spirv-val; shaders of another shape are refused;
  * a box says by its marks what the GPU's occlusion query says of it, and the two .spv.inc files are their sources' code.

Runs on Mesa's software driver inside WSL (g++, libvulkan-dev, mesa-vulkan-drivers); says so and passes when there is no WSL.

    python tests/test_shaders/run_draw_merge_test.py [folder of translated shaders]

With a folder (work/air_corpus/<name>, made by run_air_corpus.py) its vertex shaders are rewritten too, without an attribute,
and every result goes through spirv-val.
"""

import re
import shutil
import struct
import subprocess
import sys
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "work" / "draw_merge"
MARKS = ROOT / "runtime" / "graphics" / "metal" / "shaders"

# The push constants as the translator declares them: addresses of argument tables and buffers, 8 bytes each.
HEAD = """#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_ARB_shader_viewport_layer_array : require
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer Floats { vec4 v[]; };
layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer Address { uint64_t v; };
layout(push_constant) uniform P { uint64_t """ + ", ".join(f"m{i}" for i in range(21)) + """; } pc;
layout(location = 0) flat out vec4 colour;
vec2 corner(vec4 place) { return place.xy + vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1) * place.zw; }
"""
OWN = HEAD + """layout(location = 3) in uint slice;
void main() {
    gl_Position = vec4(corner(Floats(pc.m12).v[0]), 0.5, 1.0);
    gl_Layer = int(slice);
    colour = Floats(Address(pc.m0 + 64ul).v).v[0] + vec4(gl_InstanceIndex - gl_BaseInstance, gl_BaseInstance, slice, 0) * 0.125;
}
"""
FRAGMENT = """#version 460
layout(location = 0) flat in vec4 colour;
layout(location = 0) out vec4 c;
void main() { c = colour + vec4(gl_FragCoord.xy / 64.0, 0, 0); }
"""
BOX = HEAD + """void main() {
    gl_Position = vec4(corner(Floats(pc.m12).v[0]), Floats(pc.m12).v[1].x, 1.0);
    colour = vec4(0);
}
"""
# The same through the runtime's own compiler and translator: the shape the rewriting is made for.
METAL = """#include <metal_stdlib>
using namespace metal;
struct In { uint slice [[attribute(3)]]; };
struct Out { float4 p [[position]]; float4 colour [[user(locn0), flat]]; uint layer [[render_target_array_index]]; };
struct Seen { float4 p [[position]]; float4 colour [[user(locn0), flat]]; };
vertex Out fog_v(In in [[stage_in]], uint v [[vertex_id]], uint i [[instance_id]], uint base [[base_instance]],
                 constant float4& place [[buffer(7)]], constant float4& colour [[buffer(8)]]) {
    Out o;
    o.p = float4(place.xy + float2(v & 1, v >> 1) * place.zw, 0.5, 1);
    o.colour = colour + float4(i - base, base, in.slice, 0) * 0.125;
    o.layer = in.slice;
    return o;
}
fragment float4 fog_f(Seen in [[stage_in]]) { return in.colour + float4(in.p.xy / 64, 0, 0); }
"""
# Shaders the rewriting has to leave alone, and a part of the reason it gives.
USES = "colour = vec4(gl_InstanceIndex + gl_BaseInstance); gl_Position = "
REFUSED = {
    "other_slot": (USES + "Floats(Address(pc.m0 + 72ul).v).v[0] + Floats(pc.m12).v[0];", "another buffer address"),
    "table_index": (USES + "Floats(Address(pc.m0 + uint64_t(gl_VertexIndex) * 8ul).v).v[0] + Floats(pc.m12).v[0];", "constant offsets"),
    "neither": (USES + "Floats(pc.m11).v[0];", "neither buffer 7 nor buffer 8"),
    "no_base": ("colour = vec4(gl_InstanceIndex); gl_Position = Floats(pc.m12).v[0];", "no InstanceIndex or BaseInstance"),
    "helper": (USES + "Floats(seventh()).v[0];", "helper function", "uint64_t seventh() { return pc.m12; }\n"),
}


def wsl(command: str, check: bool = True) -> str:
    r = subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=600)
    if check and r.returncode:
        raise SystemExit(f"{command}\n{r.stdout}{r.stderr}")
    return r.stdout.strip()


def posix(path: Path) -> str:
    return "/mnt/" + path.drive[0].lower() + path.as_posix()[2:]


def main() -> int:
    if not shutil.which("wsl"):
        print("no WSL here: not run")
        return 0
    sys.path.insert(0, str(ROOT / "tools"))
    import toolchain
    tools = toolchain.find()
    glslc, val = tools.shader_tool("glslc"), tools.shader_tool("spirv-val")
    OUT.mkdir(parents=True, exist_ok=True)
    here = posix(ROOT)
    exe = f"'{posix(OUT / 'draw_merge_test')}'"  # not in /tmp: WSL may end, and empty it, while the translator is built
    # Twice: the address sanitizer has its tables where the drawing needs its memory (a low address).
    for out, flags in ((exe, "-fsanitize=address,undefined"), (exe[:-1] + "_draw'", "")):
        wsl(f"g++ -std=c++20 -O1 -Wall -Wextra {flags} -I'{here}/runtime' -o {out} "
            f"'{here}/tests/test_shaders/draw_merge_test.cpp' '{here}/runtime/graphics/metal/spirv_draw_merge.cpp' -lvulkan")
    run = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1) " + exe[:-1] + "_draw'"

    def compile_glsl(name: str, stage: str, source: str) -> Path:
        src, spv = OUT / f"{name}.{stage}", OUT / f"{name}.spv"
        src.write_text(source, encoding="utf-8", newline="\n")
        subprocess.run([str(glslc), "--target-env=vulkan1.3", "-O0", "-o", str(spv), str(src)], check=True)
        return spv

    def valid(spv: Path) -> str:
        r = subprocess.run([str(val), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
        return "" if r.returncode == 0 else ((r.stderr or r.stdout).strip().splitlines() or ["?"])[0]

    bad = 0

    def check(ok: bool, what: str) -> None:
        nonlocal bad
        bad += not ok
        print(("ok      " if ok else "FAILED  ") + what)

    own, frag, merged = compile_glsl("own", "vert", OWN), compile_glsl("frag", "frag", FRAGMENT), OUT / "merged.spv"
    said = wsl(f"{exe} patch '{posix(own)}' '{posix(merged)}' 3")
    check(said == "ok|80", f"a shader with an attribute of its own: {said} (reads buffer 7 by its push constant)")
    check(not valid(merged), f"spirv-val: {valid(merged) or 'valid'}")
    said = wsl(f"{run} merge '{posix(own)}' '{posix(merged)}' '{posix(frag)}'", check=False)
    check(said.endswith(", 0 differ"), f"six draws and one of six instances: {said}")

    if sys.platform == "win32":  # what builds the translator (zig, for run_msl_bench.py)
        sys.path.insert(0, str(ROOT / "tests" / "test_msl"))
        import run_msl_bench
        bench, msl = run_msl_bench.build(), OUT / "msl"
        msl.mkdir(exist_ok=True)
        (msl / "fog.metal").write_text(METAL, encoding="utf-8", newline="\n")
        r = subprocess.run([str(bench), str(msl), str(msl)], capture_output=True, text=True, errors="replace")
        vs, fs, merged = msl / "fog.fog_v@none.spv", msl / "fog.fog_f@none.spv", msl / "merged.spv"
        check(r.returncode == 0 and vs.exists() and fs.exists(), "Metal's text translated" + ("" if vs.exists() else ": " + r.stdout + r.stderr))
        said = wsl(f"{exe} patch '{posix(vs)}' '{posix(merged)}' 3")
        check(said == "ok|80" and not valid(merged), f"a translated shader: {said}, spirv-val: {valid(merged) or 'valid'}")
        said = wsl(f"{run} merge '{posix(vs)}' '{posix(merged)}' '{posix(fs)}'", check=False)
        check(said.endswith(", 0 differ"), f"six draws and one of six instances: {said}")

    for name, (body, reason, *before) in REFUSED.items():
        spv = compile_glsl(name, "vert", HEAD + "".join(before) + "void main() { " + body + " }\n")
        said = wsl(f"{exe} patch '{posix(spv)}' /tmp/none.spv none")
        check(reason in said, f"left alone, {name}: {said}")

    box, shader = compile_glsl("box", "vert", BOX), {}
    for name in ("store", "count"):
        source = MARKS / f"vis_mark_{name}.frag"
        words = [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{8})", (MARKS / f"vis_mark_{name}.frag.spv.inc").read_text())]
        shader[name] = OUT / f"vis_mark_{name}.spv"
        shader[name].write_bytes(struct.pack(f"<{len(words)}I", *words))
        check(not valid(shader[name]), f"vis_mark_{name}.frag.spv.inc: {valid(shader[name]) or 'valid'}, {len(words)} words")
        check("OpExecutionMode %main EarlyFragmentTests" in subprocess.run(
            [str(tools.shader_tool("spirv-dis")), str(shader[name])], capture_output=True, text=True).stdout and
            "early_fragment_tests" in source.read_text(), f"vis_mark_{name}: runs behind the depth test")
    said = wsl(f"{run} marks '{posix(box)}' '{posix(shader['store'])}' '{posix(shader['count'])}'", check=False)
    check(said.count("box ") == 6 and "FAILED" not in said, "marks and queries:\n          " + said.replace("\n", "\n          "))

    if len(sys.argv) > 1:
        files = sorted(Path(sys.argv[1]).glob("*_vs_*.spv"))
        into = OUT / "corpus"
        shutil.rmtree(into, ignore_errors=True)
        into.mkdir()
        listed = OUT / "list.txt"
        listed.write_text("".join(f"{posix(f.resolve())}\n" for f in files), encoding="utf-8", newline="\n")
        answers = wsl(f"while read -r f; do {exe} patch \"$f\" '{posix(into)}/'$(basename \"$f\") none; done < '{posix(listed)}'").splitlines()
        with ThreadPoolExecutor(max_workers=6) as pool:
            wrong = [e for e in pool.map(valid, sorted(into.glob("*.spv"))) if e]
        for reason, n in Counter(a.split("|")[0] for a in answers).most_common():
            print(f"        {n:5d} {reason}")
        check(len(answers) == len(files) and not wrong, f"{len(files)} translated vertex shaders, {len(wrong)} not valid after it {wrong[:3]}")
    print("FAILED" if bad else "PASSED")
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
