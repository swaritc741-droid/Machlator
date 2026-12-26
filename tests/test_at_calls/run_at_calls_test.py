#!/usr/bin/env python3
"""The file calls that take a folder's descriptor (utimensat, mkdirat, renameat, ...; darwin_errno_fs.cpp) with Darwin's
numbers. Runs in a static x86_64 Android executable on Linux or in WSL; nothing goes to a phone."""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "at_calls_test"
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def main() -> int:
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / "at_calls_test"
    rt = ROOT / "runtime"
    r = subprocess.run([str(c) for c in (
        tc.ndk_tool("clang++"), "--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g", "-w", "-static",
        "-Wl,--unresolved-symbols=ignore-all", "-I", rt, TEST_DIR / "at_calls_test.cpp",
        rt / "darwin" / "darwin_errno_fs.cpp", "-o", exe)])
    if r.returncode != 0:
        print("FAIL build")
        return 1
    if os.name == "nt":
        p = exe.as_posix()
        cmd = ["wsl.exe", "-e", f"/mnt/{p[0].lower()}{p[2:]}", "/tmp/mlr_at_calls_test"]
    else:
        cmd = [str(exe), "/tmp/mlr_at_calls_test"]
    rc = subprocess.run(cmd, timeout=60).returncode
    print("Calls with a folder's descriptor:", "PASS" if rc == 0 else "FAIL")
    return 0 if rc == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
