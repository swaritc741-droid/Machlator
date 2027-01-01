#!/usr/bin/env python3
"""Checks of the mixer units, AudioConverter, the nodes of an AVAudioEngine, OpenAL (runtime/audio) and the recorder's sound track (runtime/media) on this PC, no phone and no WSL (zig c++).

    python tests/test_audio/run_audio_units_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "audio_units_test"


def main() -> int:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    WORK.mkdir(parents=True, exist_ok=True)
    failed = 0
    for name, sources in (("audio_units_test", [ROOT / "runtime" / "audio" / "audio_converter.cpp"]), ("recorder_time_test", []),
                          ("av_graph_test", []), ("openal_test", [])):
        exe = WORK / (name + (".exe" if sys.platform == "win32" else ""))
        # zig c++ turns the undefined behaviour checks on by itself without optimisation; asked for here with it.
        subprocess.run([zig, "c++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-fsanitize=undefined",
                        "-fsanitize-trap=undefined", f"-I{ROOT / 'runtime'}", str(TEST_DIR / f"{name}.cpp"), *map(str, sources),
                        "-o", str(exe)], check=True)
        failed |= subprocess.run([str(exe)]).returncode
    return failed


if __name__ == "__main__":
    raise SystemExit(main())
