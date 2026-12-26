#!/usr/bin/env python3
"""The places and the code of the stubs that patched instructions branch to (runtime/game/stub_pool.cpp,
runtime/game/tpidrro_stubs.hpp), and what replaces pointer signing (runtime/game/pac_a_key.hpp), on this PC: g++ on Linux or in WSL (it needs /proc/self/maps); nothing goes to a phone.

    python tests/test_loader/run_stub_pool_test.py
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "stub_pool_test"


def linux_path(p: Path) -> str:
    return str(p) if sys.platform != "win32" else f"/mnt/{p.drive[0].lower()}{p.as_posix()[2:]}"


def main() -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    prefix = [] if sys.platform != "win32" else ["wsl", "-e"]
    exe = linux_path(WORK / "stub_pool_test")
    subprocess.run([*prefix, "g++", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra",
                    linux_path(ROOT / "tests" / "test_loader" / "stub_pool_test.cpp"),
                    linux_path(ROOT / "runtime" / "game" / "stub_pool.cpp"), "-o", exe], check=True)
    rc = subprocess.run([*prefix, exe]).returncode
    print("Stub pool test:", "PASS" if rc == 0 else f"FAIL (exit code {rc})")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
