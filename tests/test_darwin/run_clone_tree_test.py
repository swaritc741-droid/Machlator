#!/usr/bin/env python3
"""clonefile's folder copy (runtime/darwin/clone_tree.hpp) in WSL: a Linux file system is needed, no phone.

    python tests/test_darwin/run_clone_tree_test.py
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def main() -> int:
    source = ROOT / "tests" / "test_darwin" / "clone_tree_test.cpp"
    if sys.platform == "win32":
        text = source.as_posix()
        path = f"/mnt/{text[0].lower()}{text[2:]}"
        shell = ["wsl", "-e", "bash", "-c"]
    else:
        path, shell = str(source), ["bash", "-c"]
    exe = "/tmp/mlr_clone_tree_test"
    return subprocess.run(shell + [f"g++ -std=c++20 -O1 -Wall -Wextra '{path}' -o {exe} && {exe}"]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
