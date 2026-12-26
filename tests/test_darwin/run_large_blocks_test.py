#!/usr/bin/env python3
"""The large blocks of a program's malloc zone (runtime/darwin/large_blocks.hpp), built and run in WSL: plainly, and with
the thread checker.

    python tests/test_darwin/run_large_blocks_test.py
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = wsl_path(ROOT)
    script = (f"set -e; d=$(mktemp -d); trap 'rm -rf $d' EXIT; g++ -std=c++20 -O2 -Wall -Wextra -I{root}/runtime "
              f"{root}/tests/test_darwin/large_blocks_test.cpp"
              f" -o $d/t -pthread; $d/t")
    return subprocess.run(["wsl", "-e", "bash", "-c", script]).returncode


if __name__ == "__main__":
    sys.exit(main())
