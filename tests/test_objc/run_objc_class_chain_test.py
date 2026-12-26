#!/usr/bin/env python3
"""Builds tests/test_objc/objc_class_chain_test.cpp with the ObjC runtime alone and runs it here.

The test is about the class-chain walks (is_host_class / the refusal of a class pointer the runtime did not create, and
the isa a game writes over, 0.4.53, No Man's Sky 4.70); it needs no phone and no game. The runtime's message stubs are
arm64 assembly, so the PC build takes them from objc_owed_pc_stubs.cpp and the test calls the C lookup entry point.

    python3 tests/test_objc/run_objc_class_chain_test.py          # $CXX, clang++ or g++; on Windows WSL's g++
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCES = [
    "tests/test_objc/objc_class_chain_test.cpp",
    "tests/test_objc/objc_owed_pc_stubs.cpp",
    "runtime/objc/objc_runtime.cpp",
    "runtime/core/logger.cpp",
]


def compiler() -> str:
    for candidate in (os.environ.get("CXX"), "clang++", "clang++-18", "g++"):
        if candidate and shutil.which(candidate):
            return candidate
    raise SystemExit("no C++ compiler found (set CXX)")


def main() -> int:
    if sys.platform == "win32":  # the runtime needs a POSIX system: g++ of WSL, as run_objc_owed_test.py
        root = f"/mnt/{ROOT.drive[0].lower()}{ROOT.as_posix()[2:]}"
        out = "/tmp/mlr_objc_class_chain_test"
        return subprocess.call(["wsl", "-e", "bash", "-c", f"g++ -std=c++20 -O1 -g -w -pthread -I{root} " +
                                " ".join(f"{root}/{s}" for s in SOURCES) + f" -o {out} && {out}"])
    exe = Path(tempfile.gettempdir()) / "mlr_objc_class_chain_test"
    cmd = [compiler(), "-std=c++20", "-O1", "-g", "-I", str(ROOT)]
    cmd += [str(ROOT / s) for s in SOURCES]
    cmd += ["-o", str(exe), "-lpthread"]
    print(" ".join(cmd))
    subprocess.check_call(cmd)
    return subprocess.call([str(exe)])


if __name__ == "__main__":
    sys.exit(main())
