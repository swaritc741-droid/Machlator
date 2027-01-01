#!/usr/bin/env python3
"""local event monitor lifetime and removal ordering on a Mac (clang++, zig c++ as a fallback); no phone.

    python3 tests/test_frameworks/run_local_event_monitor_test.py
Outputs go to work/local_event_monitor_test/ (ignored by git).
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "local_event_monitor_test"
CORE = ROOT / "runtime" / "frameworks" / "frameworks_core.cpp"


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
    text = CORE.read_text(encoding="utf-8")
    start = text.index("// --- Local event monitors")
    end = text.index("// Next responders", start)
    (WORK / "local_monitor_production.inc").write_text(text[start:end], encoding="utf-8")
    exe = WORK / ("local_event_monitor_test.exe" if sys.platform == "win32" else "local_event_monitor_test")
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra", "-pthread", "-I", str(WORK),
           str(TEST_DIR / "local_event_monitor_test.cpp"), "-o", str(exe)]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    print(f">> {exe}", flush=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
