#!/usr/bin/env python3
"""The Metal runtime's resolves after the pass that drew (runtime/graphics/metal/metal_runtime_format_rules.hpp): the mean of
colours seen through an sRGB view, depth with and without its stencil, samples of the layer's format on the screen's image.

Runs on Mesa's software driver inside WSL (g++, libvulkan-dev, mesa-vulkan-drivers); says so and passes when there is no WSL.

    python tests/test_shaders/run_resolve_exec_test.py
"""

import shutil
import subprocess
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "work" / "resolve_exec"

PUSH = "layout(push_constant) uniform P { vec4 color; float depth; } p;\n"
SHADERS = {
    "vert": "#version 460\n" + PUSH + """void main() {  // one triangle over the whole target
    gl_Position = vec4(vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1) * 4.0 - 1.0, p.depth, 1.0);
}
""",
    "frag": "#version 460\n" + PUSH + "layout(location = 0) out vec4 o;\nvoid main() { o = p.color; }\n",
}


def wsl(command: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=120)


def posix(path: Path) -> str:
    return "/mnt/" + path.drive[0].lower() + path.as_posix()[2:]


def main() -> int:
    if not shutil.which("wsl"):
        print("no WSL here: not run")
        return 0
    sys.path.insert(0, str(ROOT / "tools"))
    import toolchain
    glslc = toolchain.find().shader_tool("glslc")
    OUT.mkdir(parents=True, exist_ok=True)
    for stage, source in SHADERS.items():
        src = OUT / f"resolve.{stage}"
        src.write_text(source, encoding="utf-8", newline="\n")
        subprocess.run([str(glslc), "--target-env=vulkan1.3", "-o", str(OUT / f"{stage}.spv"), str(src)], check=True)
    exe, here = f"/tmp/machlator_resolve_exec_{zlib.crc32(str(ROOT).encode()):08x}", posix(ROOT)  # one per tree
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
    for command in (f"g++ -std=c++20 -O1 -Wall -Wextra -Wno-missing-field-initializers -I'{here}/runtime' -o {exe} "
                    f"'{here}/tests/test_shaders/resolve_exec.cpp' -lvulkan",
                    f"{icd} {exe} '{posix(OUT)}/vert.spv' '{posix(OUT)}/frag.spv'"):
        r = wsl(command)
        print(r.stdout + r.stderr, end="")
        if r.returncode:
            print(f"FAILED ({r.returncode})")
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
