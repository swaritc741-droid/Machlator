#!/usr/bin/env python3
"""GoogleTest tests of the MSL source compiler on synthetic MSL (tests/test_msl/msl_test.cpp), on this PC (zig c++).

Every SPIR-V module the tests produce is then checked with spirv-val (Vulkan 1.3).

    python tests/test_msl/run_msl_test.py [--build-only]
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "msl_test"
METAL = ROOT / "runtime" / "graphics" / "metal"

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

TC = toolchain.find()
GTEST = TC.ndk / "sources" / "third_party" / "googletest"
SOURCES = [TEST_DIR / "msl_test.cpp"] + [METAL / f"{n}.cpp" for n in (
    "msl_preprocess", "msl_lexer", "msl_parser", "msl_to_air",
    "air_decode", "air_layout", "air_const_hoist", "air_rt_link", "air_lower", "air_lower_interface",
    "air_lower_memory", "air_lower_cfg", "air_lower_ops", "air_lower_textures", "air_lower_matrix", "air_lower_mesh",
    "air_lower_builtins",
    "air_cfg_struct", "metal_shaders", "spirv_relaxed", "constexpr_sampler")] + [
    TEST_DIR.parent / "test_shaders" / "air_warn_stub.cpp",  # metal_shaders.cpp's warning collector (core/logger.cpp)
    ROOT / "runtime" / "engines" / "nxnative" / "nxnative_movies.cpp"]


def run(cmd: list, check: bool = True, **kw) -> subprocess.CompletedProcess:
    str_cmd = [str(c) for c in cmd]
    print(">>", " ".join(str_cmd[:6]), "...", flush=True)
    return subprocess.run(str_cmd, check=check, **kw)


def build() -> Path:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    WORK.mkdir(parents=True, exist_ok=True)
    objs = []
    for name in ("gtest-all", "gtest_main"):
        obj = WORK / f"{name}.o"
        if not obj.exists():
            run([zig, "c++", "-target", "x86_64-windows-gnu", "-std=c++20", "-O2", "-I", GTEST / "include", "-I", GTEST, "-c",
                 GTEST / "src" / f"{name}.cc", "-o", obj])
        objs.append(obj)
    # The compiler and translator objects are shared with the bench (work/msl_bench/obj).
    sys.path.insert(0, str(TEST_DIR))
    import run_msl_bench
    lib_objs, _ = run_msl_bench.build_objects(SOURCES[1:])
    test_obj, _ = run_msl_bench.build_objects(SOURCES[:1], ["-I", str(GTEST / "include")])
    exe = WORK / "msl_test.exe"
    run([zig, "c++", "-target", "x86_64-windows-gnu", "-std=c++20", *test_obj, *lib_objs, *objs, "-o", exe])
    return exe


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-only", action="store_true")
    args = ap.parse_args()
    exe = build()
    if args.build_only:
        print(f"Built {exe}")
        return 0
    out = WORK / "spv"
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    rc = run([exe, "--gtest_color=no"], check=False, env={**os.environ, "MLR_MSL_TEST_OUT": str(out)}).returncode
    val = TC.shader_tool("spirv-val")
    bad = 0
    spvs = sorted(out.glob("*.spv"))
    for spv in spvs:
        r = subprocess.run([str(val), "--target-env", "vulkan1.3", "--uniform-buffer-standard-layout", str(spv)], capture_output=True, text=True)
        if r.returncode != 0:
            bad += 1
            print(f"spirv-val FAILED {spv.name}: {(r.stderr or r.stdout).strip()[:400]}")
    print(f"spirv-val: {len(spvs) - bad} of {len(spvs)} modules valid")
    return rc or (1 if bad else 0)


if __name__ == "__main__":
    raise SystemExit(main())
