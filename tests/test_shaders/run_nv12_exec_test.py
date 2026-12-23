#!/usr/bin/env python3
"""Runs the screen recorder's RGB -> NV12 shader and compares it with the same sums done on the CPU.

The module is the one built into the runtime (recorder_nv12.comp.spv.inc). Runs on Mesa's software driver inside WSL
(gcc, libvulkan-dev, mesa-vulkan-drivers); says so and passes when there is no WSL.

    python tests/test_shaders/run_nv12_exec_test.py
"""

import re
import shutil
import struct
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPV = ROOT / "work" / "nv12_test"


def wsl(command: str) -> subprocess.CompletedProcess:
    return subprocess.run(["wsl", "-e", "bash", "-c", command], capture_output=True, text=True, errors="replace", timeout=80)


def posix(path: Path) -> str:
    return "/mnt/" + path.drive[0].lower() + path.as_posix()[2:]


def main() -> int:
    if not shutil.which("wsl"):
        print("no WSL here: not run")
        return 0
    words = re.findall(r"0x[0-9a-fA-F]+", (ROOT / "runtime/graphics/metal/shaders/recorder_nv12.comp.spv.inc").read_text())
    SPV.mkdir(parents=True, exist_ok=True)
    (SPV / "recorder_nv12.spv").write_bytes(struct.pack(f"<{len(words)}I", *(int(w, 16) for w in words)))
    exe = "/tmp/machlator_nv12_exec"
    r = wsl(f"cc -O1 -o {exe} '{posix(ROOT)}/tests/test_shaders/nv12_exec.c' -lvulkan -lm")
    if r.returncode:
        print(r.stderr)
        return 1
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
    failed = 0
    for size in ("720 1280", "1280 720", "1078 486", "1440 3168", "2 2"):
        r = wsl(f"{icd} {exe} '{posix(SPV)}/recorder_nv12.spv' {size}")
        print((r.stdout + r.stderr).strip())
        failed |= r.returncode != 0
    print("FAILED" if failed else "PASSED")
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
