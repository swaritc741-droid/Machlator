#!/usr/bin/env python3
"""NfruFile.install keeps the old file when rename(2) fails.

Compiles the real android-app NfruFile.kt and Https.kt with tests/test_library/NfruInstallTest.kt, builds the
rename(2) interposition dylib (clang; Java's File.renameTo reaches libc rename on macOS) and runs the test on this
machine's JVM with the rename of nfru_v1_int8.pt made to fail. No network and no file of Arm's is read: the test's own
bytes come through install()'s `open` parameter.

Usage: python tests/test_library/run_nfru_install_test.py
Outputs go to work/test_nfru_install/ (ignored by git).
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402
import host_load  # noqa: E402

WORK = ROOT / "work" / "test_nfru_install"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
HERE = Path(__file__).resolve().parent


def main() -> int:
    if sys.platform != "darwin":
        print("this fault-injection test is written for macOS (dyld interposition)")
        return 1
    host_load.be_gentle()
    tc = toolchain.find(java=True, kotlin=True)
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    (WORK / "javatmp").mkdir()
    jar = WORK / "nfru_install_test.jar"
    cmd = [str(tc.kotlinc), f"-Djava.io.tmpdir={WORK / 'javatmp'}", "-jvm-target", "17", "-nowarn", "-d", str(jar),
           str(KT / "NfruFile.kt"), str(KT / "Https.kt"), str(HERE / "NfruInstallTest.kt")]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())

    clang = shutil.which("clang")
    if not clang:
        raise SystemExit("clang not found")
    dylib = WORK / "librenamefault.dylib"
    cmd = [clang, "-dynamiclib", "-o", str(dylib), str(HERE / "rename_fault.c")]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True)

    java = tc.java_home / "bin" / "java"
    run = [str(java), "-cp", f"{jar}{os.pathsep}{tc.kotlin_stdlib}", "NfruInstallTestKt", str(WORK / "files")]
    env = os.environ.copy()
    env["DYLD_INSERT_LIBRARIES"] = str(dylib)
    env["MLR_FAIL_RENAME_SUFFIXES"] = "/nfru/nfru_v1_int8.pt"
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run, env=env).returncode


if __name__ == "__main__":
    sys.exit(main())
