#!/usr/bin/env python3
"""Input without a window or a game, built and run (in WSL on Windows): a finger as the mouse and a controller's axes of the Linux host
(linux/host/touch_click.hpp, pad_axis.hpp), and what the player used last (runtime/frameworks/newest_input.hpp).

    python tests/test_linux_host/run_host_input_test.py
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
TESTS = ("touch_click_test", "pad_axis_test", "newest_input_test")


def shell_path(p: Path) -> str:
    if sys.platform != "win32":
        return str(p)
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = shell_path(ROOT)
    lines = ["set -e", "d=$(mktemp -d)", "trap 'rm -rf $d' EXIT"]
    for test in TESTS:
        lines += [f"g++ -std=c++20 -Wall -Wextra -Werror -I{root}/linux/host -I{root}/runtime/frameworks "
                  f"{root}/tests/test_linux_host/{test}.cpp -o $d/{test}", f"echo '== {test}'", f"$d/{test}"]
    shell = ["wsl", "-e", "bash", "-c"] if sys.platform == "win32" else ["bash", "-c"]
    return subprocess.run([*shell, "\n".join(lines)]).returncode


if __name__ == "__main__":
    sys.exit(main())