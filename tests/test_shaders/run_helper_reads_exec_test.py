#!/usr/bin/env python3
"""Pixel shaders whose helper pixels are kept through their texture reads (runtime/graphics/metal/spirv_helpers.hpp) draw
the same picture as without, to the bit: reads in branches, in loops, after a discard, with several ways out of the shader,
and with a write to memory. So does the form
with a swap behind each read whatever the shader is like (OtherShaderForm). The two swaps behind every read of 0.5.44 -
0.5.93 are drawn for comparison.

And the trial MACHLATOR_HELPER_END_SWAP=1 (kTranslatorAbEndSwapWrites): a shader that writes an image keeps the one swap at its
end when it has three reads or more, also where it reads again behind the write; one with two reads keeps a swap behind each;
a shader that writes no image is the same module with the trial and without.

Runs on Mesa's software driver inside WSL (gcc, g++, libvulkan-dev, mesa-vulkan-drivers); says so and passes when there is
no WSL.

    python tests/test_shaders/run_helper_reads_exec_test.py
"""

import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "work" / "helper_reads"

VERTEX = """#version 460
layout(location = 0) out vec4 v;
layout(location = 1) flat out uint which;
void main() {  // twelve thin triangles over each other: many quads that are not covered whole
    float t = float(gl_VertexIndex / 3), k = float(gl_VertexIndex % 3);
    vec2 p = vec2(sin(t * 1.7 + k * 2.1), cos(t * 2.3 + k * 2.4)) * 1.1;
    gl_Position = vec4(p, 0.5, 1.0);
    v = vec4(p * 0.5 + 0.5, t * 0.1, k);
    which = gl_VertexIndex / 3;
}
"""
HEAD = """#version 460
#extension GL_KHR_shader_subgroup_quad : require
#extension GL_EXT_demote_to_helper_invocation : require
layout(location = 0) in vec4 v;
layout(location = 1) flat in uint which;
layout(location = 0) out vec4 a;
layout(location = 1) out vec4 b;
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(set = 0, binding = 1) uniform usampler2D ints;
layout(set = 0, binding = 2, rgba32f) uniform writeonly image2D img;
void leave(bool c) { if (c) demote; }
"""
BODY = """
    ivec2 at = ivec2(gl_FragCoord.xy);
    uvec4 u = READ(texelFetch(ints, at, 0));
    vec4 s = READ(texture(tex, v.xy * 3.0));
    if (((at.x ^ (at.y >> 1)) & 1) != 0) s += READ(textureLod(tex, v.yx * 2.0, 1.0));
    for (uint i = 0u; i < (u.x & 3u); ++i) s = s.yzwx + READ(textureLod(tex, v.xy + s.xy * 0.1, float(i)));
    vec4 only_w = vec4(0.0);
    if ((u.y & 5u) == 1u) only_w = vec4(READ(texelFetch(tex, at / 2, 1)).w);
"""
SHADERS = {
    # name: (the source, where the swap has to go)
    "end": (HEAD + "void main() {" + BODY + "    a = s; b = only_w + vec4(u & 1023u); }\n", "end"),
    "discard": (HEAD + "void main() {" + BODY + "    leave((u.z & 7u) == 0u);\n    a = s + READ(textureLod(tex, s.xy, 0.0));"
                " b = only_w; }\n", "end"),
    "returns": (HEAD + "void main() {" + BODY + "    b = only_w;\n    if ((u.w & 3u) == 0u) { a = s; return; }\n"
                "    a = s * 0.5 + READ(texelFetch(tex, at / 4, 2)); }\n", "each"),
    "memory": (HEAD + "layout(early_fragment_tests) in;\nvoid main() {" + BODY + "    a = s; b = only_w;\n"
               "    if (which == 11u && !gl_HelperInvocation) imageStore(img, at, s + only_w); }\n", "each"),
    "memory_mid": (HEAD + "layout(early_fragment_tests) in;\nvoid main() {" + BODY +
                   "    if (which == 11u && !gl_HelperInvocation) imageStore(img, at, s + only_w);\n"
                   "    s += READ(textureLod(tex, v.xy * 0.5, 0.0));\n    a = s; b = only_w; }\n", "each"),
    "memory_few": (HEAD + "layout(early_fragment_tests) in;\nvoid main() {\n    ivec2 at = ivec2(gl_FragCoord.xy);\n"
                   "    vec4 s = READ(texture(tex, v.xy * 3.0)) + READ(textureLod(tex, v.yx, 1.0));\n    a = s; b = s.yzwx;\n"
                   "    if (which == 11u && !gl_HelperInvocation) imageStore(img, at, s); }\n", "each"),
    # The write between the outputs: one of them is written before it, the other at the end.
    "memory_last": (HEAD + "layout(early_fragment_tests) in;\nvoid main() {" + BODY + "    a = s;\n"
                    "    if (which == 11u && !gl_HelperInvocation) imageStore(img, at, s + only_w);\n    b = only_w; }\n", "each"),
}
# Where the swap goes with the trial, if not where it goes without. "memory" has nothing at its end the swap could go into
# (its outputs are written before the branch of the write), so it keeps a swap behind each read.
WITH_TRIAL = {"memory_mid": "end", "memory_last": "end"}
PLAIN = "#define READ(x) (x)\n"
SWAPS = """vec4 twice(vec4 x) { x.x = subgroupQuadSwapHorizontal(subgroupQuadSwapHorizontal(x.x)); return x; }
uvec4 twice(uvec4 x) { x.x = subgroupQuadSwapHorizontal(subgroupQuadSwapHorizontal(x.x)); return x; }
#define READ(x) twice(x)
"""


def wsl(command: str) -> str:
    r = subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=120)
    if r.returncode:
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
    tag = f"{zlib.crc32(str(ROOT).encode()):08x}"  # one per tree
    draw, keep, here = f"/tmp/machlator_spv_draw_{tag}", f"/tmp/machlator_helper_reads_{tag}", posix(ROOT)
    wsl(f"cc -O1 -o {draw} '{here}/tests/test_shaders/spv_draw.c' -lvulkan")
    wsl(f"g++ -std=c++20 -O1 -fsanitize=address,undefined -I'{here}/runtime' -o {keep} '{here}/tests/test_shaders/helper_reads_main.cpp'")

    def compile_glsl(name: str, stage: str, source: str) -> Path:
        src, spv = OUT / f"{name}.{stage}", OUT / f"{name}.spv"
        src.write_text(source, encoding="utf-8", newline="\n")
        subprocess.run([str(glslc), "--target-env=vulkan1.3", "-O0", "-o", str(spv), str(src)], check=True)
        return spv

    def picture(spv: Path) -> bytes:
        subprocess.run([str(val), "--target-env", "vulkan1.3", str(spv)], check=True)
        out = spv.with_suffix(".bin")
        icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
        wsl(f"{icd} {draw} '{posix(OUT)}/vertex.spv' '{posix(spv)}' '{posix(out)}'")
        return out.read_bytes()

    def differ(x: bytes, y: bytes) -> int:
        return sum(x[i:i + 16] != y[i:i + 16] for i in range(0, len(x), 16))

    compile_glsl("vertex", "vert", VERTEX)
    bad = 0
    for name, (source, where) in SHADERS.items():
        plain = compile_glsl(name, "frag", source.replace("void main()", PLAIN + "void main()"))
        kept = OUT / f"{name}_kept.spv"
        said = wsl(f"{keep} '{posix(plain)}' '{posix(kept)}'").split()
        each = OUT / f"{name}_each.spv"
        said_each = wsl(f"{keep} '{posix(plain)}' '{posix(each)}' each").split()
        swaps = compile_glsl(f"{name}_swaps", "frag", source.replace("void main()", SWAPS + "void main()"))
        trial = OUT / f"{name}_trial.spv"
        said_trial = wsl(f"{keep} '{posix(plain)}' '{posix(trial)}' writes").split()
        want, got, before = picture(plain), picture(kept), picture(swaps)
        drawn = sum(any(want[i:i + 16]) for i in range(0, len(want), 16))
        wrong = differ(want, got) + differ(want, picture(each)) + differ(want, picture(trial))
        ok = wrong == 0 and said[1] == where and said_each == [said[0], "each"] and int(said[0]) == source.count("READ(") and drawn > 3000
        ok = ok and said_trial == [said[0], WITH_TRIAL.get(name, where)] and (name in WITH_TRIAL) == (trial.read_bytes() != kept.read_bytes())
        bad += not ok
        print(f"{name}: {said[0]} reads, swap {'at the end' if said[1] == 'end' else 'behind each'}"
              f"{', at the end with the trial' if name in WITH_TRIAL and said_trial[1] == 'end' else ''}, {drawn} pixels drawn, "
              f"{wrong} differ{'' if ok else ': FAILED'} (two swaps behind each: {differ(want, before)} differ)")
    print("FAILED" if bad else "PASSED")
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())