#!/usr/bin/env python3
"""inet_pton / inet_ntop with Darwin's AF_INET6 (30) through darwin_crt.cpp. Checks the registrations, then runs a
static x86_64 Android executable directly on Linux (or WSL)."""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "inet_af_test"
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def main() -> int:
    crt = ROOT / "runtime" / "darwin" / "darwin_crt.cpp"
    text = crt.read_text(encoding="utf-8")
    bad = [s for s, f in (("_inet_pton", "darwin_inet_pton"), ("_inet_ntop", "darwin_inet_ntop"))
           if not re.search(rf'reg\("{s}", errno_synced<&{f},', text)]
    if bad:
        print("FAIL registered without the AF_INET6 translation:", ", ".join(bad))
        return 1
    print("PASS _inet_pton, _inet_ntop go through the AF_INET6 translation")
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / "inet_af_test"
    rt = ROOT / "runtime"
    r = subprocess.run([str(c) for c in (
        tc.ndk_tool("clang++"), "--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g", "-w", "-static",
        "-Wl,--unresolved-symbols=ignore-all", "-I", rt, TEST_DIR / "inet_af_test.cpp", crt, "-o", exe)])
    if r.returncode != 0:
        print("FAIL build")
        return 1
    p = str(exe)
    cmd = [p] if sys.platform != "win32" else ["wsl", "-e", f"/mnt/{p[0].lower()}{p[2:]}".replace("\\", "/")]
    rc = subprocess.run(cmd).returncode
    print("Inet AF test:", "PASS" if rc == 0 else f"FAIL (exit code {rc})")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
