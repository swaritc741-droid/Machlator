#!/usr/bin/env python3
"""Lines logged before the log file is open, and the folders of an Unreal game's saved configuration. Built and run with
g++ on Linux or in WSL; nothing goes to a phone."""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def main() -> int:
    shell = ["wsl.exe", "-e"] if os.name == "nt" else []
    p = ROOT.as_posix()
    root = f"/mnt/{p[0].lower()}{p[2:]}" if shell else p
    folder = subprocess.run([*shell, "mktemp", "-d", "/dev/shm/mlr_early_log_XXXXXX"], capture_output=True, text=True,
                            timeout=60, check=True).stdout.strip()
    rc = 0
    try:
        for name, flags in (("plain", ["-O1"]), ("asan", ["-fsanitize=address,undefined"]), ("tsan", ["-fsanitize=thread"])):
            exe, data = f"{folder}/{name}", f"{folder}/{name}_data"
            r = subprocess.run([*shell, "g++", "-std=c++20", "-g", *flags, "-I", f"{root}/runtime",
                                f"{root}/tests/test_early_log/early_log_test.cpp", f"{root}/runtime/core/logger.cpp",
                                "-o", exe, "-lpthread"], timeout=300)
            if r.returncode != 0:
                print("FAIL build", name)
                return 1
            subprocess.run([*shell, "mkdir", data], timeout=60, check=True)
            print("==", name, flush=True)
            rc |= subprocess.run([*shell, exe, data], stderr=subprocess.PIPE if name == "plain" else None,
                                 timeout=120).returncode
        # The order of the two files is the test: the first one's static initialisers run first.
        print("== static", flush=True)
        exe = f"{folder}/static"
        if subprocess.run([*shell, "g++", "-std=c++20", "-g", "-O1", "-I", f"{root}/runtime",
                           f"{root}/tests/test_early_log/static_log_test.cpp", f"{root}/runtime/core/logger.cpp",
                           "-o", exe, "-lpthread"], timeout=300).returncode != 0:
            print("FAIL build static")
            return 1
        rc |= subprocess.run([*shell, "env", f"MLR_STATIC_LOG={folder}/static.log", exe], stderr=subprocess.PIPE,
                             timeout=120).returncode
    finally:
        if folder.startswith("/dev/shm/mlr_early_log_"):
            subprocess.run([*shell, "rm", "-rf", folder], timeout=60)
    print("Early log test:", "PASS" if rc == 0 else "FAIL")
    return 1 if rc else 0


if __name__ == "__main__":
    sys.exit(main())
