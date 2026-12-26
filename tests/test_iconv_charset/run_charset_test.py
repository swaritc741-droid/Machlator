#!/usr/bin/env python3
"""locale_charset() of libiconv, which Mono's g_get_charset() calls at start (Unity Mono games such as Floppy Knights
crashed in strcmp on the unresolved stub). Checks that darwin_crt.cpp registers _locale_charset and that the function
answers "UTF-8" (as nl_langinfo(CODESET) does). A static x86_64 Android executable, run directly on Linux (or in WSL)."""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "charset_test"
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def main() -> int:
    crt = ROOT / "runtime" / "darwin" / "darwin_crt.cpp"
    if not re.search(r'reg\("_locale_charset",', crt.read_text(encoding="utf-8")):
        print("FAIL _locale_charset is not registered in darwin_crt.cpp")
        return 1
    print("PASS _locale_charset is registered")
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / "charset_test"
    rt = ROOT / "runtime"
    r = subprocess.run([str(c) for c in (
        tc.ndk_tool("clang++"), "--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g", "-w", "-static",
        "-Wl,--unresolved-symbols=ignore-all", "-I", rt, TEST_DIR / "charset_test.cpp", crt, "-o", exe)])
    if r.returncode != 0:
        print("FAIL build")
        return 1
    cmd = [str(exe)] if sys.platform != "win32" else ["wsl", "-e", f"/mnt/{exe.drive[0].lower()}{exe.as_posix()[2:]}"]
    rc = subprocess.run(cmd).returncode
    print("Charset test:", "PASS" if rc == 0 else f"FAIL (exit code {rc})")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
