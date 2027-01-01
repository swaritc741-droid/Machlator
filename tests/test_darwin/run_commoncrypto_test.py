#!/usr/bin/env python3
"""GoogleTest tests of the CommonCrypto digests (runtime/darwin/darwin_commoncrypto.cpp).

The digests do not depend on the system, so by default the tests are built for this PC with zig (zig c++) and run
here; --device builds them with the NDK and runs them on the phone over adb (/data/local/tmp), not while the game is
up. GoogleTest comes from the NDK (sources/third_party/googletest).

    python tests/test_darwin/run_commoncrypto_test.py [--device] [--build-only]
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "commoncrypto_test"
REMOTE = "/data/local/tmp/mlr_commoncrypto_test"

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

TC = toolchain.find()
GTEST = TC.ndk / "sources" / "third_party" / "googletest"
SOURCES = [TEST_DIR / "commoncrypto_test.cpp", TEST_DIR / "sha256_armv8_test.cpp", TEST_DIR / "cryptor_test.cpp",
           ROOT / "runtime" / "darwin" / "darwin_commoncrypto.cpp", ROOT / "runtime" / "darwin" / "darwin_cryptor.cpp"]
MODEL = TEST_DIR / "sha256_model"  # an <arm_neon.h> for the PC


def run(cmd: list, check: bool = True) -> subprocess.CompletedProcess:
    str_cmd = [str(c) for c in cmd]
    print(">>", " ".join(str_cmd), flush=True)
    return subprocess.run(str_cmd, check=check)


def build_host() -> Path:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found: install it or use --device")
    out = WORK / "host"
    out.mkdir(parents=True, exist_ok=True)
    gtest_obj = out / "gtest-all.o"
    if not gtest_obj.exists():
        run([zig, "c++", "-std=c++20", "-O2", "-I", GTEST / "include", "-I", GTEST, "-c",
             GTEST / "src" / "gtest-all.cc", "-o", gtest_obj])
    main_obj = out / "gtest_main.o"
    if not main_obj.exists():
        run([zig, "c++", "-std=c++20", "-O2", "-I", GTEST / "include", "-I", GTEST, "-c",
             GTEST / "src" / "gtest_main.cc", "-o", main_obj])
    exe = out / ("commoncrypto_test.exe" if sys.platform == "win32" else "commoncrypto_test")
    run([zig, "c++", "-std=c++20", "-O2", "-Wall", "-I", MODEL, "-I", ROOT / "runtime", "-I", GTEST / "include", *SOURCES,
         gtest_obj, main_obj, "-o", exe])
    return exe


def build_device() -> Path:
    clangxx = TC.ndk_tool("clang++")
    target = "--target=aarch64-linux-android34"
    out = WORK / "device"
    out.mkdir(parents=True, exist_ok=True)
    objs = []
    for name in ("gtest-all", "gtest_main"):
        obj = out / f"{name}.o"
        if not obj.exists():
            run([clangxx, target, "-std=c++20", "-O2", "-fPIE", "-I", GTEST / "include", "-I", GTEST, "-c",
                 GTEST / "src" / f"{name}.cc", "-o", obj])
        objs.append(obj)
    exe = out / "commoncrypto_test"
    run([clangxx, target, "-std=c++20", "-O2", "-Wall", "-fPIE", "-I", ROOT / "runtime", "-I", GTEST / "include",
         *SOURCES, *objs, "-static-libstdc++", "-pie", "-o", exe])
    return exe


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--device", action="store_true")
    ap.add_argument("--build-only", action="store_true")
    args = ap.parse_args()
    exe = build_device() if args.device else build_host()
    if args.build_only:
        print(f"Built {exe}")
        return 0
    if not args.device:
        return run([exe, "--gtest_color=no"], check=False).returncode
    adb = str(TC.adb)
    ps = subprocess.run([adb, "shell", "ps -A -o NAME"], capture_output=True, text=True).stdout
    if any(line.strip().endswith(":game") for line in ps.splitlines()):
        print("The game is running on the phone (a ':game' process): not running the tests now.")
        return 2
    run([adb, "shell", f"rm -rf {REMOTE} && mkdir -p {REMOTE}"])
    run([adb, "push", exe, f"{REMOTE}/commoncrypto_test"])
    return run([adb, "shell", f"chmod 755 {REMOTE}/commoncrypto_test && {REMOTE}/commoncrypto_test --gtest_color=no"],
               check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
