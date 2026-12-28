#!/usr/bin/env python3
"""Builds tests/test_objc/objc_object_type_test.cpp with the ObjC runtime alone and runs it on this PC, through WSL.

The test covers the room and the construction of the runtime's own objects when the program makes them (objc_alloc and
the other ways). It needs no phone and no game. One build runs under AddressSanitizer."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
SOURCES = [
    "tests/test_objc/objc_object_type_test.cpp",
    "runtime/objc/objc_runtime.cpp",
    "runtime/core/logger.cpp",
]
OUT = "/tmp/mlr_objc_object_type_test"


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = wsl_path(ROOT)
    srcs = " ".join(f"{root}/{s}" for s in SOURCES)
    builds = [("O2", "-O2"), ("asan", "-O1 -fsanitize=address,undefined -fno-omit-frame-pointer")]
    script = ["set -e", f"mkdir -p {OUT}"]
    for name, flags in builds:
        # -w: the runtime's warning set is the NDK compiler's (tools/build_apk.py), not this g++'s.
        script.append(f"g++ -std=c++20 {flags} -w -g -pthread -I{root}/runtime {srcs} -o {OUT}/ot_{name} &")
        script.append(f"P_{name}=$!")
    script.extend(f"wait $P_{name}" for name, _ in builds)
    # The runtime's tables live as long as the process: no leak report, memory errors only.
    script.extend(f"echo '== {name}' && ASAN_OPTIONS=detect_leaks=0 {OUT}/ot_{name}" for name, _ in builds)
    return subprocess.run(["wsl", "-e", "bash", "-c", "\n".join(script)]).returncode


if __name__ == "__main__":
    sys.exit(main())
