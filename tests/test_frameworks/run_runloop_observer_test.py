#!/usr/bin/env python3
"""CFRunLoopObserver invalidation/one-shot list lifetime on a Mac (clang++, zig c++ as a fallback); no phone.

    python3 tests/test_frameworks/run_runloop_observer_test.py
Outputs go to work/runloop_observer_test/ (ignored by git).
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "runloop_observer_test"
SHIMS = ROOT / "runtime" / "frameworks" / "darwin_compat_shims.cpp"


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
    text = SHIMS.read_text(encoding="utf-8")
    start = text.index("// CFRunLoop observers")
    end = text.index("// The main thread's sources", start)
    (WORK / "runloop_observer_production.inc").write_text(text[start:end], encoding="utf-8")
    exe = WORK / ("runloop_observer_test.exe" if sys.platform == "win32" else "runloop_observer_test")
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra", "-pthread", "-Wno-cast-function-type-mismatch", "-I", str(WORK),
           str(TEST_DIR / "runloop_observer_test.cpp"), "-o", str(exe)]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    print(f">> {exe}", flush=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
