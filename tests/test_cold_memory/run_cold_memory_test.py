#!/usr/bin/env python3
"""The game's unused memory in a file (runtime/darwin/cold_memory.cpp): contents, and moves against threads that write,
read files, unmap and protect at the same time. Runs in a static x86_64 Android executable on Linux or in WSL (with swap);
nothing goes to a phone.

    python tests/test_cold_memory/run_cold_memory_test.py [seconds of the race test]
"""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "cold_memory_test"
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def main() -> int:
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / "cold_memory_test"
    rt = ROOT / "runtime"
    r = subprocess.run([str(c) for c in (
        tc.ndk_tool("clang++"), "--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-static", "-I", rt,
        TEST_DIR / "cold_memory_test.cpp", rt / "darwin" / "cold_memory.cpp", "-o", exe)])
    if r.returncode != 0:
        print("FAIL build")
        return 1
    seconds = sys.argv[1] if len(sys.argv) > 1 else "15"
    if os.name == "nt":
        p = exe.as_posix()
        cmd = ["wsl.exe", "-e", f"/mnt/{p[0].lower()}{p[2:]}", "/var/tmp", seconds]
    else:
        cmd = [str(exe), "/var/tmp", seconds]
    rc = subprocess.run(cmd, timeout=60 + float(seconds) * 2).returncode
    print("Unused memory test:", "PASS" if rc == 0 else "FAIL")
    return 0 if rc == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
