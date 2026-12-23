#!/usr/bin/env python3
"""GoogleTest tests of runtime/engines/nxnative/nxnative_launch.cpp on this PC (zig c++): the variables, folders and
arguments an app packed by nxnative gets when the runtime starts its program in place of the shell.

    python tests/test_loader/run_nxnative_launch_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "nxnative_launch_test"

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

GTEST = toolchain.find().ndk / "sources" / "third_party" / "googletest"


def run(cmd: list, **kw) -> subprocess.CompletedProcess:
    str_cmd = [str(c) for c in cmd]
    print(">>", " ".join(str_cmd), flush=True)
    return subprocess.run(str_cmd, **kw)


def main() -> int:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / ("nxnative_launch_test.exe" if sys.platform == "win32" else "nxnative_launch_test")
    run([zig, "c++", "-std=c++20", "-O1", "-Wall", "-Wextra", "-I", ROOT / "runtime", "-I", GTEST / "include", "-I", GTEST,
         TEST_DIR / "nxnative_launch_test.cpp", ROOT / "runtime" / "engines" / "nxnative" / "nxnative_launch.cpp",
         ROOT / "runtime" / "game" / "program_image.cpp",
         GTEST / "src" / "gtest-all.cc", GTEST / "src" / "gtest_main.cc", "-o", exe], check=True)
    return run([exe, "--gtest_color=no"], cwd=WORK).returncode


if __name__ == "__main__":
    raise SystemExit(main())
