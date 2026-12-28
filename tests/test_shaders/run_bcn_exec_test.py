#!/usr/bin/env python3
"""Compares the BC decoder for GPUs without BC (shaders/bcn_decode.comp) with a driver that samples BC itself.

65536 random blocks of each format, every BC6H and BC7 mode among them: bcn_exec.c decodes them with the runtime's shader
and with Mesa's software driver inside WSL (gcc, libvulkan-dev, mesa-vulkan-drivers). BC6H and BC7 have to be the same to the
bit, the others within the rounding of either side. Then what bcn_small.glsl makes of BC4, BC5 and BC6H, EAC and ASTC HDR blocks,
read by decoders in the test: as near to the picture as it has to be. The ASTC blocks of BC1 to BC3 and BC7 are not covered. Says
so and passes when there is no WSL.

    python tests/test_shaders/run_bcn_exec_test.py
"""

import shutil
import subprocess
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def main() -> int:
    if not shutil.which("wsl"):
        print("no WSL here: not run")
        return 0
    root = "/mnt/" + ROOT.drive[0].lower() + ROOT.as_posix()[2:]
    exe = f"/tmp/machlator_bcn_exec_{zlib.crc32(str(ROOT).encode()):08x}"  # one per tree
    icd = "VK_ICD_FILENAMES=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)"
    r = subprocess.run(["wsl", "-e", "bash", "-c", f"cc -O2 -Wall -o {exe} '{root}/tests/test_shaders/bcn_exec.c' -lvulkan -lm"
                        f" && {icd} {exe}; r=$?; rm -f {exe}; exit $r"],
                       capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300)
    print((r.stdout + r.stderr).strip())
    return r.returncode


if __name__ == "__main__":
    raise SystemExit(main())
