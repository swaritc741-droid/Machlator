#!/usr/bin/env python3
"""IntelGames.libraries says IOException and removes the .part file when its rename fails.

Compiles the real android-app IntelGames.kt with tests/test_library/IntelGamesTest.kt, builds the rename(2)
interposition dylib (clang; Java's File.renameTo reaches libc rename on macOS) and runs the test on this
machine's JVM with the rename of the library made to fail. The assets and package manager are the test's own
(no APK, no phone, no network); GameActivity.kt is read only to check that the caller's runCatching fallback logs the
failure. Needs the Android SDK platform jar for the compile, clang, and macOS.

Usage: python tests/test_library/run_intel_games_test.py
Outputs go to work/test_intel_games/ (ignored by git).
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
import launcher_strings  # noqa: E402

WORK = ROOT / "work" / "test_intel_games"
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
    strings_kt = WORK / "R.kt"
    launcher_strings.test_kotlin(strings_kt)
    jar = WORK / "intel_games_test.jar"
    sources = [KT / "IntelGames.kt", HERE / "AndroidAssetsStub.kt", HERE / "AndroidPackageStubs.kt",
               HERE / "IntelGamesTest.kt", strings_kt]
    cmd = [str(tc.kotlinc), f"-Djava.io.tmpdir={WORK / 'javatmp'}", "-jvm-target", "17", "-nowarn",
           "-cp", str(tc.platform_jar), "-d", str(jar), *[str(s) for s in sources]]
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
    cp = os.pathsep.join([str(jar), str(tc.kotlin_stdlib), str(tc.platform_jar)])
    run = [str(java), "-cp", cp, "com.K1rAQu.Machlator.IntelGamesTestKt", str(WORK / "files"), str(KT / "GameActivity.kt")]
    env = os.environ.copy()
    env["DYLD_INSERT_LIBRARIES"] = str(dylib)
    env["MLR_FAIL_RENAME_SUFFIXES"] = "/x86/4242/libfoo.so"
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run, env=env).returncode


if __name__ == "__main__":
    sys.exit(main())
