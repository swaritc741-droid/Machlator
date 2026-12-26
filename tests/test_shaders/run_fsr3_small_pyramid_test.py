#!/usr/bin/env python3
"""FSR 3.1: the small pyramid (mlr_fsr3upscaler_small_pyramid.h) must make exactly the images that a frame reads of AMD's
luma pyramid and shading change pyramid, which it stands in for.

The modules are the ones built into the runtime (fsr3_*.spv.inc). Runs on Mesa's software driver inside WSL (g++,
libvulkan-dev, mesa-vulkan-drivers); says so and passes when there is no WSL.

    python tests/test_shaders/run_fsr3_small_pyramid_test.py
"""

import re
import shutil
import struct
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SHADERS = ROOT / "runtime/graphics/metal/shaders"
WORK = ROOT / "work" / "fsr3_small_pyramid_test"
PASSES = {1: "luma_pyramid", 2: "shading_change_pyramid", 9: "small_pyramid"}  # numbers of fsr3_bindings.inc
# texture (a multiple of 16, 64 at least), frame, previous frame
RUNS = ("640 368 640 360 640 360", "1280 720 1280 720 1280 720", "640 368 533 301 640 360", "640 368 640 360 480 271",
        "384 256 256 128 320 192", "336 192 333 187 333 187", "64 64 40 30 33 31")


def wsl(command: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=110)


def posix(path: Path) -> str:
    return "/mnt/" + path.drive[0].lower() + path.as_posix()[2:]


def main() -> int:
    if not shutil.which("wsl"):
        print("no WSL here: not run")
        return 0
    WORK.mkdir(parents=True, exist_ok=True)
    for number, name in PASSES.items():
        text = (SHADERS / f"fsr3_{name}.spv.inc").read_text()
        words = [int(w, 0) for w in re.findall(r"\b(?:0x[0-9a-fA-F]+|\d+)\b", re.sub(r"//.*|/\*.*?\*/", "", text))]
        (WORK / f"{number}.spv").write_bytes(struct.pack(f"<{len(words)}I", *words))
    rows = re.findall(r'\{(\d+), (\d+), (\w+), "(\w+)"\}', (SHADERS / "fsr3_bindings.inc").read_text())
    (WORK / "bindings.txt").write_text("".join(" ".join(row) + "\n" for row in rows), newline="\n")
    exe = "/tmp/machlator_fsr3_small_pyramid"
    r = wsl(f"g++ -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -o {exe} "
            f"'{posix(ROOT)}/tests/test_shaders/fsr3_small_pyramid_exec.cpp' -lvulkan")
    if r.returncode or r.stderr:
        print(r.stderr)
    if r.returncode:
        return 1
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1) LP_NUM_THREADS=4"
    with ThreadPoolExecutor(3) as pool:
        done = list(pool.map(lambda run: wsl(f"{icd} {exe} '{posix(WORK)}' {run}"), RUNS))
    for r in done:
        print((r.stdout + r.stderr).strip(), "" if r.returncode == 0 else f"<- FAILED ({r.returncode})")
    failed = any(r.returncode for r in done)
    print("FAILED" if failed else "PASSED")
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
