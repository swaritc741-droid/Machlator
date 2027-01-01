#!/usr/bin/env python3
"""delete and rename report an unwritable whiteout before changing the overlay. Runs on a Mac with clang++;
no phone, no PC, no WSL. net_vfs.cpp is built into the test with its NetCache stubbed: the mirror file is already a
local file in these paths, so the copy-up and rename logic under test never uses the network.

    python3 tests/test_vfs/run_whiteout_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "whiteout_test"


def compiler() -> list[str]:
    clang = shutil.which("clang++")
    if clang:
        return [clang]
    zig = shutil.which("zig")
    if zig:
        return [zig, "c++"]
    raise SystemExit("neither clang++ nor zig found")


def main() -> int:
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    exe = WORK / ("whiteout_test.exe" if sys.platform == "win32" else "whiteout_test")
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra", "-ffunction-sections", "-fdata-sections",
           str(TEST_DIR / "whiteout_test.cpp"), "-o", str(exe), "-lpthread"]
    if sys.platform == "darwin":
        cmd.extend(["-Wl,-dead_strip"])
    elif sys.platform.startswith("linux"):
        cmd.extend(["-Wl,--gc-sections"])
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    case_dir = WORK / "case"
    case_dir.mkdir()
    print(f">> {exe} {case_dir}", flush=True)
    return subprocess.run([str(exe), str(case_dir)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
