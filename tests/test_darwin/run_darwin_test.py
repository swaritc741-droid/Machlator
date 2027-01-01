#!/usr/bin/env python3
"""Builds the Stage 4 Darwin ABI tests and runs them on the Android device connected over adb.

The Android SDK / NDK is found by tools/toolchain.py (ANDROID_HOME, .deps/, Android Studio's default folder)."""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "darwin_test"

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

TC = toolchain.find()
CLANG = TC.ndk_tool("clang")
CLANGXX = TC.ndk_wrapper("aarch64-linux-android34-clang++")
LLD = TC.lld
ADB = TC.adb


def run(cmd: list[str | Path]) -> None:
    str_cmd = [str(c) for c in cmd]
    print(">>", " ".join(str_cmd))
    subprocess.run(str_cmd, check=True)


def main() -> int:
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)

    guest_o = WORK / "darwin_guest.o"
    guest_bin = WORK / "darwin_guest"
    run([CLANG, "--target=arm64-apple-macos15", "-O2", "-fPIC", "-fblocks", "-c", TEST_DIR / "darwin_guest.c", "-o", guest_o])
    run([
        LLD, "-flavor", "darwin", "-arch", "arm64",
        "-macosx_version_min", "15.0", "-sdk_version", "15.0",
        "-e", "_main", "-undefined", "dynamic_lookup",
        "-o", guest_bin, guest_o,
    ])

    test_exe = WORK / "darwin_device_test"
    sources = [
        TEST_DIR / "darwin_device_test.cpp",
        ROOT / "runtime" / "core" / "logger.cpp",
        ROOT / "runtime" / "loader" / "macho_parser.cpp",
        ROOT / "runtime" / "loader" / "symbol_resolver.cpp",
        ROOT / "runtime" / "loader" / "tls_manager.cpp",
        ROOT / "runtime" / "loader" / "macho_mapper.cpp",
        ROOT / "runtime" / "loader" / "macho_unwind.cpp",
        ROOT / "runtime" / "loader" / "dyld_compat.cpp",
        ROOT / "runtime" / "darwin" / "darwin_errno_fs.cpp",
        ROOT / "runtime" / "darwin" / "darwin_memory.cpp",
        ROOT / "runtime" / "core" / "heap_census.cpp",
        ROOT / "runtime" / "darwin" / "cold_memory.cpp",
        ROOT / "runtime" / "darwin" / "darwin_threads.cpp",
        ROOT / "runtime" / "darwin" / "thread_placement.cpp",
        ROOT / "runtime" / "darwin" / "darwin_dispatch.cpp",
        ROOT / "runtime" / "darwin" / "darwin_sysctl_env.cpp",
        ROOT / "runtime" / "darwin" / "darwin_crt.cpp",
        ROOT / "runtime" / "darwin" / "darwin_tsd.cpp",
        ROOT / "runtime" / "darwin" / "freed_memory.cpp",
        ROOT / "runtime" / "darwin" / "guest_locale.cpp",
        # The Darwin layer links against the rest of the runtime it calls (signals, futex sync, ObjC objects of
        # dispatch, libc++ bridge, frameworks, audio).
        ROOT / "runtime" / "darwin" / "darwin_signals.cpp",
        TEST_DIR / "report_fault_stub.cpp",  # darwin_signals.cpp's crash report (game/game_runner.cpp)
        ROOT / "runtime" / "darwin" / "darwin_sync.cpp",
        ROOT / "runtime" / "darwin" / "libcxx_bridge.cpp",
        ROOT / "runtime" / "darwin" / "libcxx_wide.cpp",
        ROOT / "runtime" / "objc" / "objc_runtime.cpp",
        ROOT / "runtime" / "frameworks" / "frameworks_core.cpp",
        ROOT / "runtime" / "audio" / "audio_shim.cpp",
        ROOT / "runtime" / "audio" / "audio_converter.cpp",
        # Games run from a PC: the darwin layer's file calls pass through runtime/vfs.
        ROOT / "runtime" / "darwin" / "darwin_commoncrypto.cpp",
        ROOT / "runtime" / "darwin" / "darwin_cryptor.cpp",
        ROOT / "runtime" / "vfs" / "net_crypto.cpp",
        ROOT / "runtime" / "vfs" / "net_client.cpp",
        ROOT / "runtime" / "vfs" / "net_cache.cpp",
        ROOT / "runtime" / "vfs" / "net_vfs.cpp",
        # What the files above call in the rest of the runtime.
        ROOT / "runtime" / "core" / "device_info.cpp",
        ROOT / "runtime" / "darwin" / "darwin_libsystem_ext.cpp",
        ROOT / "runtime" / "darwin" / "darwin_mach_host.cpp",
        ROOT / "runtime" / "darwin" / "darwin_sqlite.cpp",
        ROOT / "runtime" / "darwin" / "darwin_swift_support.cpp",
        ROOT / "runtime" / "darwin" / "sd_reads.cpp",
        ROOT / "runtime" / "media" / "game_recorder.cpp",
        ROOT / "runtime" / "darwin" / "darwin_fts.cpp",
        ROOT / "runtime" / "darwin" / "darwin_libarchive.cpp",
        ROOT / "runtime" / "frameworks" / "carbon_keylayout.cpp",
        ROOT / "runtime" / "frameworks" / "code_signature.cpp",
        ROOT / "runtime" / "frameworks" / "core_haptics.cpp",
        ROOT / "runtime" / "frameworks" / "av_audio_nodes.cpp",
        ROOT / "runtime" / "frameworks" / "curl_shims.cpp",
        ROOT / "runtime" / "frameworks" / "darwin_compat_shims.cpp",
        ROOT / "runtime" / "frameworks" / "frameworks_ext.cpp",
        ROOT / "runtime" / "frameworks" / "host_net_util.cpp",
        ROOT / "runtime" / "frameworks" / "secure_transport.cpp",
        ROOT / "runtime" / "frameworks" / "iokit_hid.cpp",
        ROOT / "runtime" / "frameworks" / "steam_bridge.cpp",
        ROOT / "runtime" / "frameworks" / "steam_input.cpp",
        ROOT / "runtime" / "frameworks" / "video_toolbox.cpp",
        ROOT / "runtime" / "frameworks" / "zip_extract.cpp",
        ROOT / "runtime" / "frameworks" / "image_decode.cpp",
        ROOT / "runtime" / "frameworks" / "av_media.cpp",
        ROOT / "runtime" / "frameworks" / "av_objects.cpp",
    ]
    run([
        CLANGXX,
        "-std=c++20",
        "-O2",
        "-Wall",
        "-Wextra",
        "-static-libstdc++",
        f"-I{ROOT / 'runtime'}",
        *[str(s) for s in sources],
        "-llog",
        "-laaudio",
        "-lmediandk",
        "-landroid",
        "-Wl,--error-limit=0",
        "-o",
        test_exe,
    ])

    if "--build-only" in sys.argv[1:]:  # no phone: the test only has to compile and link
        print("built:", test_exe)
        return 0

    remote = "/data/local/tmp/mlr_darwin_test"
    run([ADB, "shell", f"rm -rf {remote} && mkdir -p {remote}"])
    run([ADB, "push", test_exe, f"{remote}/darwin_device_test"])
    run([ADB, "push", guest_bin, f"{remote}/darwin_guest"])
    run([ADB, "shell", f"chmod 755 {remote}/darwin_device_test && {remote}/darwin_device_test {remote}/darwin_guest"])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
