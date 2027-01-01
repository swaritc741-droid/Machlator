#!/usr/bin/env python3
"""NSURLSessionTask cancellation state decisions on a Mac (clang++, zig c++ as a fallback); no phone.

    python3 tests/test_frameworks/run_url_session_cancel_test.py
Outputs go to work/url_session_cancel_test/ (ignored by git).
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "url_session_cancel_test"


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
    exe = WORK / ("url_session_cancel_test.exe" if sys.platform == "win32" else "url_session_cancel_test")
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra", "-pthread",
           str(TEST_DIR / "url_session_cancel_test.cpp"), "-o", str(exe)]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    print(">>", exe, flush=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
