#!/usr/bin/env python3
"""MSL in the shape of ANGLE's Metal back end (tests/test_msl/angle/*.metal) through the MSL source compiler, on a
PC with the host C++ compiler ($CXX, g++, clang++ or zig).

ANGLE (libGLESv2.dylib) is the OpenGL ES of SDL and cocos2d-x games on macOS (Astro Duel 2): every shader such a game
draws with reaches newLibraryWithSource: in this shape. Each source must compile for every vertex-fetch variant,
every module must pass spirv-val (Vulkan 1.3), and matrix_values.metal / trait_values.metal, whose inputs are constants, must fold under
spirv-opt to the values computed by hand (m * v, v * m, m * s, m[i], float2x2 products, unpack_snorm4x8_to_float).

    python3 -I tests/test_msl/run_angle_test.py
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "angle_test"
METAL = ROOT / "runtime" / "graphics" / "metal"
SOURCES = [TEST_DIR / "msl_bench_main.cpp", ROOT / "tests" / "test_shaders" / "air_warn_stub.cpp"] + [
    METAL / f"{n}.cpp" for n in (
        "msl_preprocess", "msl_lexer", "msl_parser", "msl_to_air",
        "air_decode", "air_layout", "air_const_hoist", "air_rt_link", "air_lower", "air_lower_interface",
        "air_lower_memory", "air_lower_cfg", "air_lower_ops", "air_lower_textures", "air_lower_matrix", "air_lower_mesh",
        "air_lower_builtins",
        "air_cfg_struct", "metal_shaders", "spirv_relaxed", "constexpr_sampler")]

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

# matrix_values.metal: outputs whose every input is a constant, as spirv-opt folds them.
EXPECTED_FOLDS = {
    "v * m (dot of v with each column)": ["10.75", "25.75", "40.75", "55.75"],
    "(m * 0.5) * float4(1, 2, 3, 4) through a helper": ["45", "50", "55", "60"],
    "column 1 of m * 0.5": ["2.5", "3", "3.5", "4"],
}
# trait_values.metal: ANGLE's prelude built-ins taking scalars, and ANGLE_tensor (metal::array) members.
EXPECTED_TRAIT_FOLDS = {
    "metal::float2 parameter: ANGLE_s1(float2(0.25, 0.75), 0, 1)": ["0.25", "0.75", "0", "1"],
    "ANGLE_length(-2.5), ANGLE_dot(3, 0.5), ANGLE_length(float2(3, 4)), ANGLE_dot(float2(1, 2), float2(3, 4))":
        ["2.5", "1.5", "5", "11"],
    "ANGLE_tensor members indexed through ANGLE_int_clamp": ["8", "6", "9.5", "10.5"],
}


def build() -> Path:
    cxx = os.environ.get("CXX") or shutil.which("g++") or shutil.which("clang++")
    zig = shutil.which("zig")
    if not cxx and not zig:
        raise SystemExit("no host C++ compiler (g++ / clang++ / zig)")
    cc = [cxx] if cxx else [zig, "c++"]
    obj_dir = WORK / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    headers = list(METAL.glob("*.hpp"))
    newest_header = max(p.stat().st_mtime for p in headers)
    objs, procs = [], []
    for s in SOURCES:
        o = obj_dir / (s.stem + ".o")
        objs.append(o)
        if not o.exists() or o.stat().st_mtime < max(s.stat().st_mtime, newest_header):
            procs.append(subprocess.Popen([*cc, "-std=c++20", "-include", "cstring", "-include", "cstdint", "-O1",
                                           "-w", "-I", str(ROOT / "runtime"), "-c", str(s), "-o", str(o)]))
    if any(p.wait() != 0 for p in procs):
        raise SystemExit("compile failed")
    exe = WORK / "msl_bench"
    subprocess.run([*cc, *map(str, objs), "-o", str(exe)], check=True)
    return exe


def const_name(v: str) -> str:
    return "%float_" + v.replace(".", "_").replace("-", "n")


def main() -> int:
    exe = build()
    out = WORK / "spv"
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    r = subprocess.run([str(exe), str(TEST_DIR / "angle"), str(out)], capture_output=True, text=True)
    lines = [ln.split("\t") for ln in r.stdout.splitlines() if ln.strip()]
    fails = 0
    for f in lines:
        ok = len(f) >= 4 and f[3] == "ok"
        fails += not ok
        print(("PASS " if ok else "FAIL ") + " ".join(f[:2]) + ("" if ok else "  " + (f[4] if len(f) > 4 else "?")))
    stems = {p.stem for p in (TEST_DIR / "angle").glob("*.metal")}
    if {f[0] for f in lines if len(f) > 3 and f[3] == "ok"} != stems:
        fails += 1
        print("FAIL not every source compiled")
    tc = toolchain.find()
    val, opt, dis = (tc.shader_tool(n) for n in ("spirv-val", "spirv-opt", "spirv-dis"))
    for spv in sorted(out.glob("*.spv")):
        v = subprocess.run([str(val), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
        if v.returncode != 0:
            fails += 1
            print(f"FAIL spirv-val {spv.name}: {(v.stdout + v.stderr).strip()[:300]}")
    for stem, expected in (("matrix_values", EXPECTED_FOLDS), ("trait_values", EXPECTED_TRAIT_FOLDS)):
        mods = sorted(out.glob(stem + ".*plain.spv"))
        if not mods:
            fails += 1
            print(f"FAIL no {stem} module")
            continue
        folded = out / (stem + ".opt.spv")
        subprocess.run([str(opt), "-O", str(mods[0]), "-o", str(folded)], check=True)
        text = subprocess.run([str(dis), str(folded)], capture_output=True, text=True, check=True).stdout
        for what, vals in expected.items():
            want = "OpConstantComposite %v4float " + " ".join(const_name(x) for x in vals)
            ok = want in text
            fails += not ok
            print(("PASS " if ok else "FAIL ") + f"folds {what} to ({', '.join(vals)})")
    print(f"{len(lines)} compiled module(s), {fails} failure(s)")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
