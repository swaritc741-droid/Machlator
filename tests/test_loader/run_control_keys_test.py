#!/usr/bin/env python3
"""Test of what keeps Control's menu presses (runtime/profiles/control/control_menu_keys.hpp) on this PC (zig c++). Run after
a change of it or of runtime/game/code_signature.hpp.

    python tests/test_loader/run_control_keys_test.py [the game's program]          (only read)
    python tests/test_loader/run_control_keys_test.py --print <the game's program>  (the hashes for the header)
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "control_keys_test"


def main() -> int:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / ("control_keys_test.exe" if sys.platform == "win32" else "control_keys_test")
    subprocess.run([zig, "c++", "-std=c++20", "-O2", "-fsanitize=undefined", "-Wall", "-Wextra", "-I", str(ROOT / "runtime"),
                    str(ROOT / "tests" / "test_loader" / "control_keys_test.cpp"), "-o", str(exe)], check=True)
    return subprocess.run([str(exe), *sys.argv[1:]]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
