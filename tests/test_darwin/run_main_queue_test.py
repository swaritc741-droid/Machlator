#!/usr/bin/env python3
"""Builds tests/test_darwin/main_queue_test.cpp with the runtime's dispatch and ObjC code and runs it on this PC, through
WSL: the main queue is not run again from inside one of its own blocks, the run loop's own work is, and a queue that is
released too often stays. No phone and no game needed; what the test never reaches comes from main_queue_pc_stubs.cpp."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
SOURCES = [
    "tests/test_darwin/main_queue_test.cpp",
    "tests/test_darwin/main_queue_pc_stubs.cpp",
    "runtime/darwin/darwin_dispatch.cpp",
    "runtime/darwin/darwin_sync.cpp",
    "runtime/objc/objc_runtime.cpp",
    "runtime/core/logger.cpp",
]
OUT = "/tmp/mlr_main_queue_test"


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = wsl_path(ROOT)
    srcs = " ".join(f"{root}/{s}" for s in SOURCES)
    script = "\n".join([
        "set -e",
        f"mkdir -p {OUT}",
        # -w: the runtime's warning set is the NDK compiler's (tools/build_apk.py), not this g++'s.
        f"g++ -std=c++20 -O1 -g -w -fpermissive -pthread -I{root}/runtime {srcs} -o {OUT}/main_queue",
        f"timeout 60 {OUT}/main_queue",
    ])
    return subprocess.run(["wsl", "-e", "bash", "-c", script]).returncode


if __name__ == "__main__":
    sys.exit(main())
