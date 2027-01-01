#!/usr/bin/env python3
"""a readdir error in the middle of fts's folder listing becomes FTS_DNR, not a cut listing. Runs here with
clang++ (zig c++ as a fallback); no phone, no WSL.

    python3 tests/test_darwin/run_fts_readdir_error_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "fts_readdir_error_test"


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
    exe = WORK / ("fts_readdir_error_test.exe" if sys.platform == "win32" else "fts_readdir_error_test")
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra",
           str(TEST_DIR / "fts_readdir_error_test.cpp"), "-o", str(exe)]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
