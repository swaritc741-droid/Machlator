#!/usr/bin/env python3
"""Steam Cloud saves on Android (runtime/frameworks/steam_cloud.cpp): whole sessions of a game - the sync before it, what it
changes, the upload after it - against a stand-in Steam client. Runs on Linux or in WSL; nothing goes to a phone."""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def main() -> int:
    if os.name != "nt":
        return subprocess.run(["python3", str(Path(__file__).with_name("steam_cloud_test.py")), str(ROOT)]).returncode
    p = ROOT.as_posix()
    root = f"/mnt/{p[0].lower()}{p[2:]}"
    return subprocess.run(["wsl.exe", "-e", "python3", f"{root}/tests/test_steam_cloud/steam_cloud_test.py", root]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
