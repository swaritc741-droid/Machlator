#!/usr/bin/env python3
"""Runs MetalFX's spatial scaler as the runtime records it (two compute passes) and checks the picture: no texel from
beyond the content, plain colours unchanged, nothing left unwritten, next to nothing outside the input's range.

The modules are the ones built into the runtime (mtlfx_upscale.spv.inc, mtlfx_rcas.spv.inc). Runs on Mesa's software
driver inside WSL (gcc, libvulkan-dev, mesa-vulkan-drivers); says so and passes when there is no WSL.

    python tests/test_shaders/run_mtlfx_spatial_test.py
"""

import re
import shutil
import struct
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "mtlfx_spatial_test"
# texture, content, output, bits of the output's format
RUNS = ("1280 720 1280 720 1920 1080 8", "960 540 960 540 1920 1080 16", "1280 720 1067 603 1920 1080 16", "1600 900 1600 900 2340 1080 8",
        "1920 1080 1279 719 1920 1080 8", "64 64 33 31 97 100 16")


def wsl(command: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=80)


def posix(path: Path) -> str:
    return "/mnt/" + path.drive[0].lower() + path.as_posix()[2:]


def main() -> int:
    if not shutil.which("wsl"):
        print("no WSL here: not run")
        return 0
    WORK.mkdir(parents=True, exist_ok=True)
    for name in ("mtlfx_upscale", "mtlfx_rcas"):
        text = (ROOT / f"runtime/graphics/metal/shaders/{name}.spv.inc").read_text()
        words = [int(w, 0) for w in re.findall(r"\b(?:0x[0-9a-fA-F]+|\d+)\b", re.sub(r"//.*|/\*.*?\*/", "", text))]
        (WORK / f"{name}.spv").write_bytes(struct.pack(f"<{len(words)}I", *words))
    exe = "/tmp/machlator_mtlfx_spatial"
    r = wsl(f"cc -O2 -Wall -Wextra -Wno-missing-field-initializers -o {exe} '{posix(ROOT)}/tests/test_shaders/mtlfx_spatial_exec.c' -lvulkan -lm")
    if r.returncode or r.stderr:
        print(r.stderr)
    if r.returncode:
        return 1
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1) LP_NUM_THREADS=4"
    with ThreadPoolExecutor(3) as pool:
        done = list(pool.map(lambda run: wsl(f"{icd} {exe} '{posix(WORK)}/mtlfx_upscale.spv' '{posix(WORK)}/mtlfx_rcas.spv' {run}"), RUNS))
    for r in done:
        print((r.stdout + r.stderr).strip(), "" if r.returncode == 0 else f"<- FAILED ({r.returncode})")
    failed = any(r.returncode for r in done)
    print("FAILED" if failed else "PASSED")
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
