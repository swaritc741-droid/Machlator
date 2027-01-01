#!/usr/bin/env python3
"""the fire-time decisions and NSTimer count of a repeating CFRunLoopTimer (zig c++; no phone, no WSL).

    python tests/test_frameworks/run_cf_runloop_timer_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "cf_runloop_timer_test"


def main() -> int:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / ("cf_runloop_timer_test" + (".exe" if sys.platform == "win32" else ""))
    cmd = [zig, "c++", "-std=c++20", "-O1", "-Wall", "-Wextra",
           str(Path(__file__).resolve().parent / "cf_runloop_timer_test.cpp"), "-o", str(exe)]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
