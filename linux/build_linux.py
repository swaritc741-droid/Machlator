#!/usr/bin/env python3
"""Builds the Linux (glibc, aarch64) runtime: one executable that a Steam compatibility tool starts.

Runs inside the image of linux/docker (linux/build.sh starts it). The source list is the same as the APK's:
android-app/CMakeLists.txt, add_library(machlator ...) and its target_sources, minus the JNI bridge, plus linux/host.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from translator_id import mesh_translator_id, msl_translator_id, translator_id  # noqa: E402

CMAKE_LISTS = ROOT / "android-app" / "CMakeLists.txt"
HOST_DIR = ROOT / "linux" / "host"
OUT_DIR = ROOT / "linux" / "out"
CXX_ROOT = Path("/opt/ndkcxx")
TARGET = "--target=aarch64-linux-gnu"
ARCH_FLAGS = ["-march=armv8.2-a+lse+rcpc"]
ANDROID_ONLY = {"jni_bridge.cpp", "vk_driver_loader.cpp"}
GRADLE_KTS = ROOT / "android-app" / "build.gradle.kts"
STEAM_DIR = ROOT / "linux" / "steam"
PACKAGE = "machlator-linux-arm64.tar.gz"
FFMPEG_LIB = Path("/opt/ffmpeg8/lib")
FFMPEG_SONAMES = ("libavutil.so.60", "libswresample.so.6", "libswscale.so.9", "libavcodec.so.62", "libavformat.so.62")


def apk_version() -> str:
    m = re.search(r'versionName = "([^"]+)"', GRADLE_KTS.read_text(encoding="utf-8"))
    return m.group(1) if m else "linux-dev"


def package(exe: Path, version: str) -> Path:
    """The compatibility tool as one folder, machlator/, to extract into Steam's compatibilitytools.d."""
    import shutil
    import tarfile

    stage = OUT_DIR / "package" / "machlator"
    shutil.rmtree(stage.parent, ignore_errors=True)
    stage.mkdir(parents=True)
    subprocess.check_call(["llvm-strip", "-o", str(stage / "machlator"), str(exe)])
    (stage / "version").write_text(version + "\n", encoding="utf-8")
    for name in ("compatibilitytool.vdf", "toolmanifest.vdf", "machlator-tool"):
        shutil.copy2(STEAM_DIR / name, stage / name)
    for name in ("LICENSE", "THIRD_PARTY_NOTICES.md"):
        shutil.copy2(ROOT / name, stage / name)
    # FFmpeg for movies (linux/docker/Dockerfile builds it), by soname: linux/host/android_media.cpp opens lib/ first.
    if all((FFMPEG_LIB / name).exists() for name in FFMPEG_SONAMES):
        (stage / "lib").mkdir()
        for name in FFMPEG_SONAMES:
            subprocess.check_call(["llvm-strip", "-o", str(stage / "lib" / name), str((FFMPEG_LIB / name).resolve())])
        shutil.copy2(FFMPEG_LIB.parent / "COPYING.LGPLv2.1", stage / "lib" / "COPYING.LGPLv2.1")
    else:
        print(f"no FFmpeg in {FFMPEG_LIB}: the package plays movies only with the system's FFmpeg 8")

    def normalize(info: tarfile.TarInfo) -> tarfile.TarInfo:
        info.uid = info.gid = 0
        info.uname = info.gname = ""
        info.mode = 0o755 if info.isdir() or info.name.endswith(("/machlator", "/machlator-tool")) else 0o644
        return info

    out = OUT_DIR / PACKAGE
    with tarfile.open(out, "w:gz") as tar:
        tar.add(stage, arcname="machlator", filter=normalize)
    return out


def cmake_sources(target: str, command: str = "add_library", keyword: str = "SHARED") -> list[Path]:
    text = CMAKE_LISTS.read_text(encoding="utf-8")
    m = re.search(rf"{command}\({re.escape(target)} {keyword}\s(.*?)\)", text, re.S)
    if not m:
        raise SystemExit(f"{command}({target} {keyword} ...) not found in {CMAKE_LISTS}")
    out = []
    for line in m.group(1).splitlines():
        line = line.strip().strip('"')
        if not line or line.startswith("#"):
            continue
        line = line.replace("${RUNTIME_DIR}", str(ROOT / "runtime"))
        p = Path(line) if os.path.isabs(line) else CMAKE_LISTS.parent / line
        out.append(p.resolve())
    return out


def ninja_escape(s: str) -> str:
    return s.replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    ap.add_argument("-k", type=int, default=1, help="ninja: keep going until this many jobs failed")
    ap.add_argument("--version", default=os.environ.get("MLR_VERSION") or apk_version())
    ap.add_argument("--package", action="store_true", help=f"also write linux/out/{PACKAGE}")
    args = ap.parse_args()

    core = cmake_sources("machlator")
    profiles = cmake_sources("machlator", "target_sources", "PRIVATE")
    host = sorted(HOST_DIR.glob("*.cpp"))
    # host_tls.cpp first: its thread_local is the executable's first TLS variable (see host_tls.cpp).
    host.sort(key=lambda p: p.name != "host_tls.cpp")
    sources = host + [p for p in core + profiles if p.name not in ANDROID_ONLY]

    cxxflags = [
        TARGET, "-std=c++20", "-O2", *ARCH_FLAGS, "-Wall", "-Wextra", "-Wno-missing-field-initializers",
        "-Wno-unused-parameter", "-fPIC", "-gline-tables-only", "-fno-omit-frame-pointer",
        # The Android ABI keeps x18 for the platform, as Apple's does; guest code never expects it preserved by us,
        # but runtime trampolines written for Android may rely on it being left alone.
        "-ffixed-x18",
        "-Wthread-safety", "-D_LIBCPP_ENABLE_THREAD_SAFETY_ANNOTATIONS", "-DNDEBUG",
        "-fno-semantic-interposition", "-DMLR_LINUX_HOST=1",
        "-nostdinc++", f"-isystem{CXX_ROOT}/include/c++/v1", f"-isystem{CXX_ROOT}/include/aarch64-linux-gnu/c++/v1",
        f"-I{ROOT / 'runtime'}", f"-I{ROOT / 'linux' / 'compat'}",
        "-include", "mlr_linux_compat.h",
    ]
    per_file = {
        "game_runner.cpp": [f"-DMLR_BUILD_VERSION_RAW={args.version}"],
        "metal_shaders.cpp": [f"-DMLR_TRANSLATOR_ID=0x{translator_id()}ULL",
                              f"-DMLR_MSL_TRANSLATOR_ID=0x{msl_translator_id()}ULL",
                              f"-DMLR_MESH_TRANSLATOR_ID=0x{mesh_translator_id()}ULL"],
        "android_media.cpp": ["-isystem/opt/ffmpeg8/include"],  # FFmpeg 8 headers; the libraries are opened at run time
    }
    ldflags = [
        TARGET, "-fuse-ld=lld", "-nostdlib++", "-pie", "-Wl,--no-undefined", "-Wl,--error-limit=0", "-Wl,--export-dynamic-symbol=mlr_*",
        f"{CXX_ROOT}/lib/libc++.a", f"{CXX_ROOT}/lib/libc++abi.a", f"{CXX_ROOT}/lib/libunwind.a",
        "-lxcb", "-ldl", "-lpthread", "-lm", "-lrt",
    ]

    obj_dir = OUT_DIR / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    lines = [
        "ninja_required_version = 1.10",
        f"cxxflags = {' '.join(cxxflags)}",
        "rule cxx",
        "  command = clang++ $cxxflags $extra -MD -MF $out.d -c $in -o $out",
        "  depfile = $out.d",
        "  deps = gcc",
        "  description = CXX $in",
        "rule link",
        f"  command = clang++ $in {' '.join(ldflags)} -o $out",
        "  description = LINK $out",
    ]
    objs = []
    for src in sources:
        rel = src.relative_to(ROOT)
        obj = obj_dir / (str(rel).replace("/", "_").replace("\\", "_") + ".o")
        objs.append(obj)
        lines.append(f"build {ninja_escape(str(obj))}: cxx {ninja_escape(str(src))}")
        extra = per_file.get(src.name)
        if extra:
            lines.append(f"  extra = {' '.join(extra)}")
    exe = OUT_DIR / "machlator"
    lines.append(f"build {ninja_escape(str(exe))}: link {' '.join(ninja_escape(str(o)) for o in objs)}")
    (OUT_DIR / "build.ninja").write_text("\n".join(lines) + "\n", encoding="utf-8")
    rc = subprocess.call(["ninja", "-f", str(OUT_DIR / "build.ninja"), f"-j{args.j}", f"-k{args.k}"], cwd=OUT_DIR)
    if rc == 0:
        print(f"built {exe}")
        if args.package:
            print(f"packaged {package(exe, args.version)}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
