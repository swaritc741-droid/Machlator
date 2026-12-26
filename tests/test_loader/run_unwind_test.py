#!/usr/bin/env python3
"""Builds tests/test_loader/unwind_test.cpp with the runtime's unwind tables as a static x86-64 Android program (NDK) and
runs it on this PC, through WSL. No phone and no game needed."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

RT = ROOT / "runtime"
SOURCES = [
    ROOT / "tests/test_loader/unwind_test.cpp",
    RT / "loader/macho_unwind.cpp",
    RT / "core/logger.cpp",
]
EXE = ROOT / "work" / "unwind_test" / "unwind_test"


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    EXE.parent.mkdir(parents=True, exist_ok=True)
    clang = toolchain.find().ndk_tool("clang++")
    # The rest of the runtime is left out: what the test never calls stays unresolved.
    build = [clang, "--target=x86_64-linux-android34", "-std=c++20", "-O2", "-g", "-w", "-static", "-Wl,--eh-frame-hdr",
             "-Wl,--unresolved-symbols=ignore-all", "-I", RT, *SOURCES, "-o", EXE]
    if rc := subprocess.run([str(a) for a in build]).returncode:
        return rc
    # Copied: a program on the Windows drive starts slowly and may not be marked executable.
    script = f"d=$(mktemp -d); cp '{wsl_path(EXE)}' $d/t; chmod +x $d/t; timeout 100 $d/t; r=$?; rm -rf $d; exit $r"
    return subprocess.run(["wsl", "-e", "bash", "-c", script]).returncode


if __name__ == "__main__":
    sys.exit(main())
