#!/usr/bin/env python3
"""Builds tests/test_darwin/dispatch_test.cpp with the runtime's dispatch code and runs it on this PC, through WSL: the
queues' order and exclusion, dispatch_apply, dispatch_after and timers. No phone and no game needed. --thread, --address:
with that sanitizer, less work. Anything else goes to the test ('times': what an idle call costs)."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
SOURCES = [
    "tests/test_darwin/dispatch_test.cpp",
    "tests/test_darwin/main_queue_pc_stubs.cpp",
    "runtime/darwin/darwin_dispatch.cpp",
    "runtime/darwin/darwin_sync.cpp",
    "runtime/objc/objc_runtime.cpp",
    "runtime/core/logger.cpp",
]
OUT = "/tmp/mlr_dispatch_test"


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = wsl_path(ROOT)
    srcs = " ".join(f"{root}/{s}" for s in SOURCES)
    args = sys.argv[1:]
    checks = "thread" if "--thread" in args else "address,undefined" if "--address" in args else ""
    rest = " ".join(a for a in args if not a.startswith("--")) or ("5" if checks else "")
    flags = f"-fsanitize={checks}" if checks else ""
    # setarch -R: ThreadSanitizer cannot live with the address layout of newer kernels.
    start = "ASAN_OPTIONS=detect_leaks=0 setarch -R" if checks else ""
    script = "\n".join([
        "set -e",
        f"mkdir -p {OUT}",
        # -w: the runtime's warning set is the NDK compiler's (tools/build_apk.py), not this g++'s.
        f"g++ -std=c++20 -O1 -g -w -fpermissive -pthread {flags} -I{root}/runtime {srcs} -o {OUT}/dispatch",
        f"{start} timeout 200 {OUT}/dispatch {rest} 2>&1 | grep -v 'MLR_GCD'",
        "exit ${PIPESTATUS[0]}",
    ])
    return subprocess.run(["wsl", "-e", "bash", "-c", script]).returncode


if __name__ == "__main__":
    sys.exit(main())
