"""Builds and runs test_heap_guard.cpp and test_heap_census.cpp: the heap check (runtime/core/heap_guard.cpp) and the heap
census (heap_census.cpp) behind the linker's --wrap options.

Two programs of each. One of Linux's own compiler and libc, and one of the NDK's for an x86_64 Android, linked statically, which
runs on a plain Linux kernel: the phone's libc++, libc and, above all, its emulated thread_local, which allocates a
thread's variables with malloc. 0.4.99 passed the first and ran out of stack in the second way on the phone.

    python tests/test_darwin/run_heap_guard_test.py        (Windows: the programs run in WSL)
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import build_apk  # noqa: E402
import toolchain  # noqa: E402

CORE = [ROOT / "runtime" / "core" / "heap_guard.cpp", ROOT / "runtime" / "core" / "heap_census.cpp"]
TESTS = {"test_heap_guard.cpp": [[], ["thread"]], "test_heap_census.cpp": [[]]}  # the runs of each, by their arguments
WRAP = [f"-Wl,--wrap={f}" for f in build_apk.HEAP_GUARD_WRAP]
FLAGS = ["-std=c++20", "-O2", "-g", "-Wall", "-Wextra", "-fno-omit-frame-pointer", "-fno-builtin-malloc",
         "-fno-builtin-free", f"-I{ROOT / 'runtime'}"]


def linux(p: Path | str) -> str:
    s = str(p)
    return f"/mnt/{s[0].lower()}{s[2:]}".replace("\\", "/") if os.name == "nt" else s


def run(args: list[str], in_linux: bool) -> int:
    return subprocess.run((["wsl.exe", "-e"] if in_linux and os.name == "nt" else []) + args).returncode


def one(test: str, runs: list[list[str]], tmp: Path) -> bool:
    sources = [ROOT / "tests" / "test_darwin" / test, *CORE]
    host, phone = tmp / f"{test}.host", tmp / f"{test}.phone"
    flags = [f"-I{linux(ROOT / 'runtime')}" if f.startswith("-I") else f for f in FLAGS]
    print(f"== {test}: Linux's compiler and libc ==", flush=True)
    if run(["g++", *flags, "-DMLR_HEAP_GUARD_WRAP", *map(linux, sources), "-static-libstdc++", "-static-libgcc",
            *WRAP, "-pthread", "-o", linux(host)], True):
        return False
    good = all([run([linux(host), *args], True) == 0 for args in runs])
    print(f"== {test}: the NDK's compiler, libc++ and libc (x86_64 Android, static) ==", flush=True)
    if run([str(toolchain.find().ndk_tool("clang++")), "--target=x86_64-linux-android34", *FLAGS, *map(str, sources), "-static", *WRAP,
            "-o", str(phone)], False):
        return False
    for args in runs:
        if rc := run([linux(phone), *args], True):
            print(f"ended with {rc}" + (" (a crash)" if rc < 0 or rc > 128 else ""))
            good = False
    return good


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        good = all([one(test, runs, Path(tmp)) for test, runs in TESTS.items()])
    print("heap check and census:", "OK" if good else "FAILED")
    return 0 if good else 1


if __name__ == "__main__":
    raise SystemExit(main())
