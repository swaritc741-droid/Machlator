#!/usr/bin/env python3
"""What the runtime writes into the settings of a game Feral Interactive brought to the Mac (feral_settings.hpp). Runs in a
static x86_64 Android executable on Linux or in WSL; nothing goes to a phone."""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "feral_test"
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def main() -> int:
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / "feral_settings_test"
    r = subprocess.run([str(c) for c in (
        tc.ndk_tool("clang++"), "--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-static",
        "-I", ROOT / "runtime", TEST_DIR / "feral_settings_test.cpp", "-o", exe)])
    if r.returncode != 0:
        print("FAIL build")
        return 1
    cmd = [str(exe)]
    if os.name == "nt":
        p = exe.as_posix()
        cmd = ["wsl.exe", "-e", f"/mnt/{p[0].lower()}{p[2:]}"]
    rc = subprocess.run(cmd, timeout=60).returncode
    print("Settings of Feral's games:", "PASS" if rc == 0 else "FAIL")
    return 0 if rc == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
