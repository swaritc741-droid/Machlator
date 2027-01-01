#!/usr/bin/env python3
"""recorder close must report fsync/close failures and keep the partial file. Builds and runs the real
runtime/media/recorder_close.hpp decision on a Mac (clang++, zig c++ as a fallback); no Android APIs or phone.

    python3 tests/test_media/run_recorder_close_test.py
Outputs go to work/recorder_close_test/ (ignored by git).
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "recorder_close_test"


def compiler() -> list[str]:
    clang = shutil.which("clang++")
    if clang:
        return [clang]
    zig = shutil.which("zig")
    if zig:
        return [zig, "c++"]
    raise SystemExit("neither clang++ nor zig found")


def main() -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / ("recorder_close_test.exe" if sys.platform == "win32" else "recorder_close_test")
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror",
           str(TEST_DIR / "recorder_close_test.cpp"), "-o", str(exe)]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    print(">>", exe, flush=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
