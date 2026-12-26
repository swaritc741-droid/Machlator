#!/usr/bin/env python3
"""Draws with the functions of exec_draw/draw_exec.metal, compiled from source by the MSL compiler, on this PC's graphics card
(tests/test_shaders/draw_exec.c) and compares the pixels with the values worked out here: inputs of a fragment function that
the vertex function has no output for (varying_link.hpp fills them with (0, 0, 0, 1)), [[barycentric_coord]],
get_sample_position.

Says so and passes without a graphics card.

    python tests/test_msl/run_draw_exec_test.py
"""

import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
WORK = ROOT / "work" / "msl_bench" / "draw_exec"
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(HERE))
import run_msl_bench  # noqa: E402
import toolchain  # noqa: E402

SIDE = 16


def weights(x, y):
    b, c = (x + 0.5) / SIDE / 2, (y + 0.5) / SIDE / 2
    return [1 - b - c, b, c, 1]


def main() -> int:
    if sys.platform != "win32":
        print("runs on Windows only (draw_exec.c): not run")
        return 0
    WORK.mkdir(parents=True, exist_ok=True)
    bench = run_msl_bench.build()
    r = subprocess.run([str(bench), str(HERE / "exec_draw"), str(WORK)], capture_output=True, text=True, errors="replace")
    if r.returncode or "\tfail\t" in r.stdout:
        print(r.stdout + r.stderr)
        return 1
    tc = toolchain.find()
    sysroot = Path(tc.ndk_tool("llvm-as")).parents[1] / "sysroot" / "usr" / "include"
    for name in ("vulkan", "vk_video"):  # by themselves: the rest of that folder is Android's C library
        if (sysroot / name).is_dir():
            (WORK / name).mkdir(exist_ok=True)
            for h in (sysroot / name).glob("*.h"):
                (WORK / name / h.name).write_bytes(h.read_bytes())
    exe = WORK / "draw_exec.exe"
    subprocess.run(["zig", "cc", "-target", "x86_64-windows-gnu", "-O1", "-w", "-I", str(WORK), str(ROOT / "tests" / "test_shaders" / "draw_exec.c"),
                    "-o", str(exe)], check=True)
    module = lambda name: WORK / f"draw_exec.{name}@none.spv"
    cases = {
        # fragment function: (what the link does, the pixel at x, y)
        "lacking_f": ("moved 0 added 3", lambda x, y: [8, 4, 0, 4]),
        "weights_f": ("moved 0 added 0", weights),
        "sample_f": ("moved 0 added 0", lambda x, y: [0.5, 0.5, 0.25, 0.25]),  # targets have one sample here
    }
    bad = ran = 0
    for name, (told, pixel) in cases.items():
        vs = WORK / f"linked_{name}.spv"
        r = subprocess.run([str(bench), "--link", str(module("corners_v")), str(module(name)), str(vs)], capture_output=True, text=True)
        if not r.stdout.startswith(told):
            bad += 1
            print(f"{name}: the link says '{r.stdout.strip()}', not '{told}'")
        if told.endswith("added 0") and vs.read_bytes() != module("corners_v").read_bytes():
            bad += 1
            print(f"{name}: nothing to link, and the module is another")
        for spv in (vs, module(name)):
            chk = subprocess.run([str(tc.shader_tool("spirv-val")), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
            if chk.returncode:
                bad += 1
                print(f"{spv.name}: invalid SPIR-V: {(chk.stderr or chk.stdout).strip()[:400]}")
        r = subprocess.run([str(exe), str(vs), str(module(name)), str(WORK / "out.bin")], capture_output=True, text=True, timeout=60)
        if r.returncode == 3:
            print(f"no graphics card here: not run ({r.stderr.strip()})")
            return 1 if bad else 0
        if r.returncode:
            bad += 1
            print(f"{name}: failed ({r.returncode}) {r.stderr.strip()}")
            continue
        ran += 1
        got = struct.unpack(f"<{SIDE * SIDE * 4}f", (WORK / "out.bin").read_bytes())
        wrong = [(x, y, got[(y * SIDE + x) * 4:][:4], pixel(x, y)) for y in range(SIDE) for x in range(SIDE)
                 if any(abs(g - w) > 1e-4 for g, w in zip(got[(y * SIDE + x) * 4:][:4], pixel(x, y)))]
        if wrong:
            bad += 1
            print(f"{name}: {len(wrong)} wrong pixels, the first: {wrong[0]}")
    print(f"draws: {ran} of {len(cases)}: " + ("FAILED" if bad else "PASSED"))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
