#!/usr/bin/env python3
"""old_mac window levels against a Mac's real CoreGraphics (zig c++; no phone, no WSL).

Keys 0..20 are compared with CGWindowLevelForKey, or with the constants of CGWindowLevel.h off macOS.

    python tests/test_frameworks/run_window_level_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "window_level_test"


def main() -> int:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / ("window_level_test" + (".exe" if sys.platform == "win32" else ""))
    cmd = [zig, "c++", "-std=c++20", "-O1", "-Wall", "-Wextra",
           str(Path(__file__).resolve().parent / "window_level_test.cpp"), "-o", str(exe)]
    if sys.platform == "darwin":
        cmd += ["-framework", "CoreGraphics"]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
