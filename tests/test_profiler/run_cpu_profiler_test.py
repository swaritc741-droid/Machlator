#!/usr/bin/env python3
"""Runs the CPU function profiler's test on this PC through WSL (Linux, g++): plain and with AddressSanitizer."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
OUT = "/tmp/mlr_profiler_test"


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = wsl_path(ROOT)
    src = f"{root}/tests/test_profiler/cpu_profiler_test.cpp {root}/runtime/game/cpu_profiler.cpp"
    flags = "-std=c++20 -O1 -fno-omit-frame-pointer -fno-optimize-sibling-calls -Wall -Wextra -rdynamic -pthread -g"
    script = f"set -e\nmkdir -p {OUT}\n"
    for name, extra in (("plain", ""), ("asan", "-fsanitize=address,undefined")):
        script += f"echo '== {name}'\ng++ {flags} {extra} {src} -o {OUT}/{name} -ldl\n{OUT}/{name}\n{OUT}/{name} intel\n"
    return subprocess.run(["wsl", "-e", "bash", "-c", script]).returncode


if __name__ == "__main__":
    sys.exit(main())