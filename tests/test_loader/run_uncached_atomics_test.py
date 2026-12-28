#!/usr/bin/env python3
"""Atomics on GPU memory the CPU sees uncached (runtime/core/uncached_memory.*) and the stubs in front of the game's atomic
instructions (runtime/game/atomic_stubs.hpp), on this PC: g++ on Linux or in WSL; nothing goes to a phone.

    python tests/test_loader/run_uncached_atomics_test.py
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "uncached_atomics_test"


def linux_path(p: Path) -> str:
    return str(p) if sys.platform != "win32" else f"/mnt/{p.drive[0].lower()}{p.as_posix()[2:]}"


def main() -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    prefix = [] if sys.platform != "win32" else ["wsl", "-e"]
    exe = linux_path(WORK / "uncached_atomics_test")
    subprocess.run([*prefix, "g++", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-pthread",
                    linux_path(ROOT / "tests" / "test_loader" / "uncached_atomics_test.cpp"),
                    linux_path(ROOT / "runtime" / "core" / "uncached_memory.cpp"),
                    linux_path(ROOT / "runtime" / "core" / "logger.cpp"), "-o", exe], check=True)
    rc = subprocess.run([*prefix, exe]).returncode
    print("Uncached atomics test:", "PASS" if rc == 0 else f"FAIL (exit code {rc})")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
