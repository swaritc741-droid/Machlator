#!/usr/bin/env python3
"""mach_vm_remap with a size near UINT64_MAX must fail instead of wrapping its rounding to one page. The runner
extracts mach_vm_remap_impl unchanged from runtime/darwin/darwin_libsystem_ext.cpp, builds it into a small Android
binary with only the runtime hooks it names stubbed, and runs that binary on the first online adb device (no app build).

    python3 tests/test_darwin/run_mach_vm_remap_test.py
"""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "mach_vm_remap_test"
SOURCE = ROOT / "runtime" / "darwin" / "darwin_libsystem_ext.cpp"
MARKER = "// @PRODUCTION_MACH_VM_REMAP@"
REMOTE = "/data/local/tmp/mach_vm_remap_test"

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

TC = toolchain.find()


def run(cmd: list, check: bool = False, **kw) -> subprocess.CompletedProcess:
    str_cmd = [str(c) for c in cmd]
    print(">>", " ".join(str_cmd), flush=True)
    return subprocess.run(str_cmd, check=check, **kw)


def production_fragment() -> str:
    text = SOURCE.read_text(encoding="utf-8")
    start = text.index("// --- mach_vm_remap")
    end = text.index("// --- this process's figures", start)
    fragment = text[start:end]
    if "int mach_vm_remap_impl(" not in fragment:
        raise SystemExit("mach_vm_remap_impl was not found in darwin_libsystem_ext.cpp")
    return fragment


def online_device() -> str | None:
    if os.environ.get("ANDROID_SERIAL"):
        return os.environ["ANDROID_SERIAL"]
    devices = subprocess.run([str(TC.adb), "devices"], capture_output=True, text=True)
    for line in devices.stdout.splitlines()[1:]:
        parts = line.split()
        if len(parts) == 2 and parts[1] == "device":
            return parts[0]
    return None


def main() -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    template = (TEST_DIR / "mach_vm_remap_test.cpp").read_text(encoding="utf-8")
    if MARKER not in template:
        raise SystemExit("the production-code marker is missing from mach_vm_remap_test.cpp")
    generated = WORK / "mach_vm_remap_test.cpp"
    generated.write_text(template.replace(MARKER, production_fragment()), encoding="utf-8")
    exe = WORK / "mach_vm_remap_test"
    cmd = [TC.ndk_tool("clang++"), "--target=aarch64-linux-android34", "-std=c++20", "-O1", "-Wall", "-Wextra",
           "-ffunction-sections", "-fdata-sections", "-fPIE", generated, "-static-libstdc++",
           "-Wl,--gc-sections", "-pie", "-o", exe]
    build = run(cmd)
    if build.returncode:
        return build.returncode
    serial = online_device()
    if not serial:
        print("mach_vm_remap test: no online adb device")
        return 2
    push = run([TC.adb, "-s", serial, "push", exe, REMOTE])
    if push.returncode:
        return push.returncode
    chmod = run([TC.adb, "-s", serial, "shell", f"chmod 755 {REMOTE}"])
    if chmod.returncode:
        return chmod.returncode
    print(f">> adb -s {serial} shell {REMOTE}", flush=True)
    return subprocess.run([str(TC.adb), "-s", serial, "shell", REMOTE]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
