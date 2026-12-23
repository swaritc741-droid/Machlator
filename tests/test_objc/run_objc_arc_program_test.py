#!/usr/bin/env python3
"""Builds tests/test_objc/objc_arc_program_test.cpp with the ObjC runtime alone and runs it on this PC, through WSL.

The test covers a program built with ARC whose own -dealloc methods give memory back (objc::set_arc_program), the scheme
of nxnative's graphics. It needs no phone and no game. Each optimisation level is built and run with the switch on and
off, and one build runs under AddressSanitizer."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
SOURCES = [
    "tests/test_objc/objc_arc_program_test.cpp",
    "runtime/objc/objc_runtime.cpp",
    "runtime/core/logger.cpp",
]
OUT = "/tmp/mlr_objc_arc_program_test"


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = wsl_path(ROOT)
    srcs = " ".join(f"{root}/{s}" for s in SOURCES)
    builds = [("O0", "-O0"), ("O2", "-O2"), ("asan", "-O1 -fsanitize=address,undefined -fno-omit-frame-pointer")]
    script = [f"set -e", f"mkdir -p {OUT}"]
    for name, flags in builds:
        # -w: the runtime's warning set is the NDK compiler's (tools/build_apk.py), not this g++'s.
        script.append(f"g++ -std=c++20 {flags} -w -g -pthread -I{root}/runtime {srcs} -o {OUT}/ap_{name}")
        # The runtime's tables live as long as the process: no leak report, memory errors only.
        script.append(f"echo '== {name}' && export ASAN_OPTIONS=detect_leaks=0 && {OUT}/ap_{name} && {OUT}/ap_{name} off")
    res = subprocess.run(["wsl", "-e", "bash", "-c", "\n".join(script)])
    return res.returncode


if __name__ == "__main__":
    sys.exit(main())
