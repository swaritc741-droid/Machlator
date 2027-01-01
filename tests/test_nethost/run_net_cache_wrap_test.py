#!/usr/bin/env python3
"""NetCache's off + len arithmetic must not wrap. Builds the real net_cache.cpp / net_client.cpp on a Mac
with clang++ (zig c++ as a fallback), with only Linux's fallocate shimmed; no network is contacted by the test.

    python3 tests/test_nethost/run_net_cache_wrap_test.py
Outputs go to work/net_cache_wrap_test/ (ignored by git).
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "net_cache_wrap_test"

FALLOC = """#pragma once
#include <sys/types.h>
#define FALLOC_FL_KEEP_SIZE 1
#define FALLOC_FL_PUNCH_HOLE 2
static inline int fallocate(int, int, off_t, off_t) { return 0; }
"""
AUXV = """#pragma once
#define AT_HWCAP 16
static inline unsigned long getauxval(unsigned long) { return 0; }
"""


def compiler() -> list[str]:
    clang = shutil.which("clang++")
    if clang:
        return [clang]
    zig = shutil.which("zig")
    if zig:
        return [zig, "c++"]
    raise SystemExit("neither clang++ nor zig found")


def main() -> int:
    include = WORK / "include" / "linux"
    include.mkdir(parents=True, exist_ok=True)
    (include / "falloc.h").write_text(FALLOC, encoding="utf-8")
    sys_include = WORK / "include" / "sys"
    sys_include.mkdir(parents=True, exist_ok=True)
    (sys_include / "auxv.h").write_text(AUXV, encoding="utf-8")
    exe = WORK / ("net_cache_wrap_test.exe" if sys.platform == "win32" else "net_cache_wrap_test")
    rt = ROOT / "runtime"
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra", "-I", str(WORK / "include"),
           "-DMSG_NOSIGNAL=0", "-DSOCK_CLOEXEC=0", "-DSOCK_NONBLOCK=0", "-Dfdatasync=fsync", "-Dst_mtim=st_mtimespec",
           str(TEST_DIR / "net_cache_wrap_test.cpp"),
           str(rt / "vfs" / "net_cache.cpp"), str(rt / "vfs" / "net_client.cpp"), str(rt / "vfs" / "net_crypto.cpp"),
           str(rt / "darwin" / "darwin_commoncrypto.cpp"),
           "-o", str(exe), "-pthread"]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    print(f">> {exe}", flush=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
