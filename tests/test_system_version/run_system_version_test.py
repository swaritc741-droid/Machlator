#!/usr/bin/env python3
"""/System/Library/CoreServices/SystemVersion.plist served by remap_darwin_path (darwin_errno_fs.cpp): Python's
platform.mac_ver() reads it, and Ren'Py tells a Mac from it (Doki Doki Literature Club Plus took its Windows save
folder without it). Runs remap_darwin_path in a static x86_64 Android executable (Linux or WSL), then reads the file
it serves the way platform.mac_ver() does (plistlib, ProductVersion)."""

from __future__ import annotations

import plistlib
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "system_version_test"
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def linux(p: Path) -> str:
    """[p] as the program sees it: on Windows it runs in WSL."""
    s = str(p)
    return f"/mnt/{s[0].lower()}{s[2:]}".replace("\\", "/") if sys.platform == "win32" else s


def here(p: str) -> str:
    """The other way round."""
    return f"{p[5].upper()}:{p[6:]}" if sys.platform == "win32" and p.startswith("/mnt/") else p


def main() -> int:
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / "system_version_test"
    rt = ROOT / "runtime"
    r = subprocess.run([str(c) for c in (
        tc.ndk_tool("clang++"), "--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g", "-w", "-static",
        "-Wl,--unresolved-symbols=ignore-all", "-I", rt, TEST_DIR / "system_version_test.cpp",
        rt / "darwin" / "darwin_errno_fs.cpp", "-o", exe)])
    if r.returncode != 0:
        print("FAIL build")
        return 1
    with tempfile.TemporaryDirectory() as d:
        bundle, user = Path(d) / "Game.app", Path(d) / "data"
        bundle.mkdir()
        user.mkdir()
        p = subprocess.run((["wsl", "-e"] if sys.platform == "win32" else []) + [linux(exe), linux(bundle), linux(user)],
                           capture_output=True, text=True, encoding="utf-8")
        print(p.stdout, end="")
        ok = p.returncode == 0
        path = next((l[5:] for l in p.stdout.splitlines() if l.startswith("PATH ")), "")
        if ok and path:
            with open(here(path), "rb") as f:
                pl = plistlib.load(f)  # what platform._mac_ver_xml() does
            v = pl.get("ProductVersion", "")
            good = v == "15.5"
            print(("ok  " if good else "FAIL") + f" plistlib reads ProductVersion '{v}' (platform.mac_ver()[0])")
            ok = ok and good
    print("System version test:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
