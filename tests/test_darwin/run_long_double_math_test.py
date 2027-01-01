#!/usr/bin/env python3
"""The *l functions of Darwin's <math.h> registered for arm64 Mac programs (runtime/darwin/long_double_math.hpp),
called through the table and compared with a Mac's own functions. Runs here with clang++ (zig c++ as a fallback).

    python3 tests/test_darwin/run_long_double_math_test.py
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "long_double_math_test"


def sdk_names() -> list[str]:
    sdk = subprocess.run(["xcrun", "--show-sdk-path"], capture_output=True, text=True)
    if sdk.returncode:
        raise SystemExit("xcrun --show-sdk-path failed")
    names = []
    for line in (Path(sdk.stdout.strip()) / "usr/include/math.h").read_text().splitlines():
        m = re.match(
            r"extern\s+(?:long\s+double|int|long\s+int|long\s+long\s+int)\s+([a-z][a-z0-9]*l)\s*\(([^;]*)\)\s*;",
            line.strip())
        if m and ("long double" in m.group(2) or m.group(1) == "nanl"):
            names.append("_" + m.group(1))
    return names


def check_against_sdk() -> bool:
    if sys.platform != "darwin":
        return True
    sdk = sdk_names()
    if not sdk:
        print("FAIL: no long-double *l functions found in the macOS SDK math.h")
        return False
    table = re.findall(r'reg\s*\(\s*"(_[^"]+)"', (ROOT / "runtime/darwin/long_double_math.hpp").read_text())
    test = (TEST_DIR / "long_double_math_test.cpp").read_text()
    names_row = re.search(r"kNames\[\] = \{(.*?)\};", test, re.S)
    if not names_row:
        print("FAIL: long_double_math_test.cpp has no kNames table")
        return False
    test_names = re.findall(r'"(_[A-Za-z0-9_]+)"', names_row.group(1))
    ok = True
    for label, names in (("registration table", table), ("test list", test_names)):
        missing = sorted(set(sdk) - set(names))
        extra = sorted(set(names) - set(sdk))
        duplicates = sorted({n for n in names if names.count(n) != 1})
        if not missing and not extra and not duplicates:
            continue
        ok = False
        print(f"FAIL: {label} does not match every long-double *l function declared in the macOS SDK math.h")
        if missing:
            print("  missing:", ", ".join(missing))
        if extra:
            print("  extra:", ", ".join(extra))
        if duplicates:
            print("  duplicate:", ", ".join(duplicates))
    return ok


def compiler() -> list[str]:
    clang = shutil.which("clang++")
    if clang:
        return [clang]
    zig = shutil.which("zig")
    if zig:
        return [zig, "c++"]
    raise SystemExit("neither clang++ nor zig found")


def main() -> int:
    if not check_against_sdk():
        return 1
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / ("long_double_math_test.exe" if sys.platform == "win32" else "long_double_math_test")
    build = subprocess.run([*compiler(), "-std=c++20", "-O2", "-Wall", "-Wextra",
                            str(TEST_DIR / "long_double_math_test.cpp"), "-o", str(exe)])
    if build.returncode:
        return build.returncode
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
