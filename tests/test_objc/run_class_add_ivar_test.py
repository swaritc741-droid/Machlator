#!/usr/bin/env python3
"""class_addIvar refuses a size whose end overflows, without changing the class. Runs on a Mac with clang++;
no phone, no WSL. objc_added_ivars_test does not build here (the runtime expects Linux's gettid and its aarch64 message
trampoline is ELF assembly), so this small host build hides __aarch64__ and aliases gettid to getpid; neither path is
part of class_addIvar's arithmetic.

    python3 tests/test_objc/run_class_add_ivar_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "class_add_ivar_test"


def compiler() -> str:
    clang = shutil.which("clang++")
    if clang:
        return clang
    raise SystemExit("clang++ not found")


def main() -> int:
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    exe = WORK / "class_add_ivar_test"
    cmd = [compiler(), "-std=c++20", "-O1", "-g", "-U__aarch64__", "-Dgettid=getpid", "-I", str(ROOT),
           str(TEST_DIR / "class_add_ivar_test.cpp"), str(TEST_DIR / "objc_owed_pc_stubs.cpp"),
           str(ROOT / "runtime" / "objc" / "objc_runtime.cpp"), "-o", str(exe), "-lpthread"]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    print(f">> {exe}", flush=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
