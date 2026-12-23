#!/usr/bin/env python3
"""H.264 parameter sets and the pictures of a VideoToolbox session (runtime/frameworks/picture_decoder.hpp) on this PC
(zig c++), over decoders that behave as Android's do: no phone, no WSL.

    python tests/test_frameworks/run_picture_decoder_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "picture_decoder_test"


def main() -> int:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / ("picture_decoder_test" + (".exe" if sys.platform == "win32" else ""))
    subprocess.run([zig, "c++", "-std=c++20", "-O1", "-Wall", "-Wextra",
                    str(Path(__file__).resolve().parent / "picture_decoder_test.cpp"), "-o", str(exe)], check=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
