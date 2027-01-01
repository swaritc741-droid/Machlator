#!/usr/bin/env python3
"""x86 fcw/fsw changed through a Darwin signal-handler mcontext come back into the guest registers (zig c++).

    python tests/test_darwin/run_x86_signal_registers_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "x86_signal_registers_test"


def main() -> int:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / ("x86_signal_registers_test" + (".exe" if sys.platform == "win32" else ""))
    cmd = [zig, "c++", "-std=c++20", "-O1", "-Wall", "-Wextra", "-I", str(ROOT),
           str(Path(__file__).resolve().parent / "x86_signal_registers_test.cpp"), "-o", str(exe)]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
