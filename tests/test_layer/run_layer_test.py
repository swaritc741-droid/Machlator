#!/usr/bin/env python3
"""NSView's backing layer for SDL 3's GLES path on ANGLE (runtime/frameworks, layer classes as the Metal runtime makes
them): a static x86_64 Android executable, run directly on Linux (or in WSL on Windows)."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "layer_test"
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def main() -> int:
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / "layer_test"
    rt = ROOT / "runtime"
    subprocess.run([str(c) for c in (
        tc.ndk_tool("clang++"), "--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g", "-w", "-static",
        "-Wl,--unresolved-symbols=ignore-all", "-I", rt, TEST_DIR / "layer_test.cpp",
        rt / "objc" / "objc_runtime.cpp", ROOT / "tests" / "test_app_extras" / "frameworks_core_pc.cpp",
        rt / "frameworks" / "frameworks_ext.cpp", rt / "frameworks" / "host_net_util.cpp",
        rt / "frameworks" / "secure_transport.cpp", rt / "frameworks" / "av_audio_nodes.cpp", rt / "audio" / "audio_converter.cpp",
        rt / "loader" / "symbol_resolver.cpp", rt / "loader" / "macho_parser.cpp", rt / "loader" / "macho_mapper.cpp",
        "-o", exe)], check=True)
    cmd = [str(exe)] if sys.platform != "win32" else ["wsl", "-e", f"/mnt/{exe.drive[0].lower()}{exe.as_posix()[2:]}"]
    rc = subprocess.run(cmd).returncode
    print("Layer test:", "PASS" if rc == 0 else f"FAIL (exit code {rc})")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
