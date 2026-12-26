#!/usr/bin/env python3
"""Builds tests/test_darwin/cond_signals_test.cpp with the runtime's synchronisation module and runs it on this PC, through WSL.
No phone and no game needed. --thread: with the thread sanitizer. 'times': what a signal costs."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ["tests/test_darwin/cond_signals_test.cpp", "runtime/darwin/darwin_sync.cpp", "runtime/core/logger.cpp"]


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = wsl_path(ROOT)
    srcs = " ".join(f"{root}/{s}" for s in SOURCES)
    args = sys.argv[1:]
    flags = "-fsanitize=thread" if "--thread" in args else ""
    start = "setarch -R" if flags else ""  # ThreadSanitizer cannot live with the address layout of newer kernels
    rest = " ".join(a for a in args if not a.startswith("--"))
    script = "\n".join([
        "set -e",
        "d=$(mktemp -d)",
        "trap 'rm -rf $d' EXIT",
        f"g++ -std=c++20 -O2 -g -w -pthread {flags} -I{root}/runtime {srcs} -o $d/t",
        f"{start} timeout 100 $d/t {rest}",
    ])
    return subprocess.run(["wsl", "-e", "bash", "-c", script]).returncode


if __name__ == "__main__":
    sys.exit(main())