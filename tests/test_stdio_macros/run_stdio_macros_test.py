#!/usr/bin/env python3
"""Darwin's getc_unlocked / putc_unlocked macros on bionic's FILE, through __srget / __swbuf of darwin_crt.cpp (Ren'Py's
Python reads its scripts this way). Checks that darwin_crt.cpp registers ___srget, ___swbuf, _flockfile and
_funlockfile, then runs the macros on real files. A static x86_64 Android executable, run directly on Linux (or WSL);
bionic's FILE has the same layout on arm64 (LP64)."""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "stdio_macros_test"
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def main() -> int:
    crt = ROOT / "runtime" / "darwin" / "darwin_crt.cpp"
    text = crt.read_text(encoding="utf-8")
    missing = [s for s in ("___srget", "___swbuf", "_flockfile", "_funlockfile") if not re.search(rf'reg\("{s}",', text)]
    if missing:
        print("FAIL not registered in darwin_crt.cpp:", ", ".join(missing))
        return 1
    print("PASS ___srget, ___swbuf, _flockfile, _funlockfile are registered")
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / "stdio_macros_test"
    rt = ROOT / "runtime"
    r = subprocess.run([str(c) for c in (
        tc.ndk_tool("clang++"), "--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g", "-w", "-static",
        "-Wl,--unresolved-symbols=ignore-all", "-I", rt, TEST_DIR / "stdio_macros_test.cpp", crt, "-o", exe)])
    if r.returncode != 0:
        print("FAIL build")
        return 1
    with tempfile.TemporaryDirectory() as d:
        cmd = [str(exe), d] if sys.platform != "win32" else [
            "wsl", "-e", f"/mnt/{exe.drive[0].lower()}{exe.as_posix()[2:]}", "/tmp"]
        rc = subprocess.run(cmd).returncode
    print("Stdio macros test:", "PASS" if rc == 0 else f"FAIL (exit code {rc})")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
