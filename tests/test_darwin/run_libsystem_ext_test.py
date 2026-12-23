#!/usr/bin/env python3
"""GoogleTest tests of the Darwin / framework calls added for Control (0.1.70).

Default: on this PC (zig c++) -- UCKeyTranslate over the U.S. 'uchr' layout and libarchive's tar.bz2 writer with its
bzip2 encoder (libsystem_ext_host_test.cpp). The archives the tests write are then opened with Python's own bz2 and
tarfile modules, an independent reader of both formats.

--device: on the phone over adb, against libmachlator.so of the last tools/build_apk.py run (built with --core-only
first if there is none) -- get / make / setcontext, named semaphores, Mach thread suspend / get_state / resume, libobjc
weak references, the os_log formatter (libsystem_ext_device_test.cpp). Not while the game is up.

    python tests/test_darwin/run_libsystem_ext_test.py [--device] [--build-only]
"""

from __future__ import annotations

import argparse
import bz2
import io
import random
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "libsystem_ext_test"
REMOTE = "/data/local/tmp/mlr_libsystem_ext_test"
SO = ROOT / "work" / "apk_build" / "lib" / "arm64-v8a" / "libmachlator.so"

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

TC = toolchain.find()
GTEST = TC.ndk / "sources" / "third_party" / "googletest"
HOST_SOURCES = [TEST_DIR / "libsystem_ext_host_test.cpp", ROOT / "runtime" / "frameworks" / "carbon_keylayout.cpp",
                ROOT / "runtime" / "darwin" / "darwin_libarchive.cpp"]


def run(cmd: list, check: bool = True, **kw) -> subprocess.CompletedProcess:
    str_cmd = [str(c) for c in cmd]
    print(">>", " ".join(str_cmd), flush=True)
    return subprocess.run(str_cmd, check=check, **kw)


def build_host() -> Path:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found: install it or use --device")
    out = WORK / "host"
    out.mkdir(parents=True, exist_ok=True)
    objs = []
    for name in ("gtest-all", "gtest_main"):
        obj = out / f"{name}.o"
        if not obj.exists():
            run([zig, "c++", "-std=c++20", "-O2", "-I", GTEST / "include", "-I", GTEST, "-c",
                 GTEST / "src" / f"{name}.cc", "-o", obj])
        objs.append(obj)
    exe = out / ("libsystem_ext_host_test.exe" if sys.platform == "win32" else "libsystem_ext_host_test")
    run([zig, "c++", "-std=c++20", "-O2", "-Wall", "-I", ROOT / "runtime", "-I", GTEST / "include", *HOST_SOURCES,
         *objs, "-o", exe])
    return exe


def check_archives(out: Path) -> int:
    """Opens what the host tests wrote with Python's bz2 / tarfile. Returns the number of failures."""
    failures = 0

    def fail(msg: str) -> None:
        nonlocal failures
        failures += 1
        print("ARCHIVE CHECK FAILED:", msg)

    try:
        if bz2.decompress((out / "empty.bz2").read_bytes()) != b"":
            fail("empty.bz2 is not empty")
        if bz2.decompress((out / "one.bz2").read_bytes()) != b"x":
            fail("one.bz2 != b'x'")
        if bz2.decompress((out / "runs.bz2").read_bytes()) != (out / "runs.raw").read_bytes():
            fail("runs.bz2 does not give runs.raw back")
        with tarfile.open(out / "plain.tar") as t:
            m = t.getmember("src/shader.metal")
            if t.extractfile(m).read() != b"kernel void k() {}\n":
                fail("plain.tar: wrong contents")
        data = bz2.decompress((out / "multi.tar.bz2").read_bytes())
        with tarfile.open(fileobj=io.BytesIO(data), format=tarfile.PAX_FORMAT) as t:
            names = t.getnames()
            long_name = "d" * 120 + "/" + "n" * 150 + ".metal"
            want = ["a.metal", "empty", long_name, "zeros.bin", "random.bin", "text.txt"]
            if names != want:
                fail(f"multi.tar.bz2 members {names[:3]}... != {want[:3]}...")
            sizes = {m.name: m.size for m in t.getmembers()}
            for name, size in (("a.metal", 50_000), ("empty", 0), ("zeros.bin", 2_000_000), ("random.bin", 300_000),
                               ("text.txt", 1_500_000)):
                if sizes.get(name) != size:
                    fail(f"{name}: size {sizes.get(name)} != {size}")
            if t.extractfile(long_name).read() != b"long name\n":
                fail("long (pax) name: wrong contents")
            if t.extractfile("zeros.bin").read() != bytes(2_000_000):
                fail("zeros.bin is not zeros")
            text = t.extractfile("text.txt").read()
            if not text.startswith((b"float4", b"return", b"kernel", b"void", b"{", b"}", b"\n", b"texture2d", b"x",
                                    b"0.5")):
                fail("text.txt does not look like the generated text")
        print(f"Archive check: bz2 / tarfile read every archive ({len(data)} bytes of tar in multi.tar.bz2)")
    except Exception as e:  # noqa: BLE001 - any read error is a failure of the writer
        fail(f"{type(e).__name__}: {e}")
    return failures


def write_streams(folder: Path) -> None:
    """Streams of the real libbz2 for the Bzip2 tests: N.bz2 and what is in them, N.raw."""
    rnd = random.Random(1)
    words = [b"kernel", b"void", b"float4", b"return", b"\n", b" ", b"{", b"}", b"0.5"]
    data = [b"", b"a" * 1_000_000, b"".join(rnd.choice(words) for _ in range(400_000)), rnd.randbytes(250_000),
            bytes(range(256)) * 900, b"".join(bytes([i % 251]) * (i % 600) for i in range(3000))]
    for i, (raw, level) in enumerate(zip(data, (9, 9, 9, 1, 5, 2))):
        (folder / f"{i}.raw").write_bytes(raw)
        (folder / f"{i}.bz2").write_bytes(bz2.compress(raw, level))


def build_device() -> Path:
    if not SO.exists():
        run([sys.executable, ROOT / "tools" / "build_apk.py", "--core-only"])
    clangxx = TC.ndk_tool("clang++")
    target = "--target=aarch64-linux-android34"
    out = WORK / "device"
    out.mkdir(parents=True, exist_ok=True)
    objs = []
    for name in ("gtest-all", "gtest_main"):
        obj = out / f"{name}.o"
        if not obj.exists():
            run([clangxx, target, "-std=c++20", "-O2", "-fPIE", "-I", GTEST / "include", "-I", GTEST, "-c",
                 GTEST / "src" / f"{name}.cc", "-o", obj])
        objs.append(obj)
    exe = out / "libsystem_ext_device_test"
    run([clangxx, target, "-std=c++20", "-O2", "-Wall", "-fPIE", "-I", ROOT / "runtime", "-I", GTEST / "include",
         TEST_DIR / "libsystem_ext_device_test.cpp", *objs, "-L", SO.parent, "-lmachlator", "-static-libstdc++",
         "-pie", "-llog", "-o", exe])
    return exe


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--device", action="store_true")
    ap.add_argument("--build-only", action="store_true")
    args = ap.parse_args()
    if not args.device:
        exe = build_host()
        if args.build_only:
            print(f"Built {exe}")
            return 0
        out = WORK / "out"
        if out.exists():
            shutil.rmtree(out)
        out.mkdir(parents=True)
        streams = WORK / "bzip2_in"
        streams.mkdir(exist_ok=True)
        write_streams(streams)
        rc = run([exe, "--gtest_color=no"], check=False, env={**__import__("os").environ,
                                                              "MLR_LIBARCHIVE_OUT": str(out),
                                                              "MLR_BZIP2_IN": str(streams)}).returncode
        bad = check_archives(out)
        return rc or (1 if bad else 0)
    exe = build_device()
    if args.build_only:
        print(f"Built {exe}")
        return 0
    adb = str(TC.adb)
    ps = subprocess.run([adb, "shell", "ps -A -o NAME"], capture_output=True, text=True).stdout
    if any(line.strip().endswith(":game") for line in ps.splitlines()):
        print("The game is running on the phone (a ':game' process): not running the tests now.")
        return 2
    run([adb, "shell", f"rm -rf {REMOTE} && mkdir -p {REMOTE}"])
    run([adb, "push", exe, f"{REMOTE}/libsystem_ext_device_test"])
    run([adb, "push", SO, f"{REMOTE}/libmachlator.so"])
    return run([adb, "shell", f"chmod 755 {REMOTE}/libsystem_ext_device_test && cd {REMOTE} && "
                f"LD_LIBRARY_PATH={REMOTE} ./libsystem_ext_device_test --gtest_color=no"], check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
