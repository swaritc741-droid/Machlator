#!/usr/bin/env python3
"""SteamRuntime.download keeps the old client and reports the error when current.tmp cannot be renamed.

Compiles the real android-app SteamHost.kt, SteamRuntimePackage.kt, SteamCm.kt, SteamHostIdle.kt and Https.kt with
tests/test_library/SteamRuntimeTest.kt. The test answers Valve's package URL from memory (no network, nothing of
Valve's read) and runs on this machine's JVM with rename(2) of runtime/current failed through dyld interposition.
Needs the Android SDK platform jar for the compile (toolchain.find), clang, and macOS.

Usage: python tests/test_library/run_steam_runtime_test.py
Outputs go to work/test_steam_runtime/ (ignored by git).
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

WORK = ROOT / "work" / "test_steam_runtime"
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
    jar = WORK / "steam_runtime_test.jar"
    sources = [KT / "SteamHost.kt", KT / "SteamRuntimePackage.kt", KT / "SteamCm.kt", KT / "SteamHostIdle.kt", KT / "Https.kt",
               HERE / "AndroidLogStub.kt", HERE / "SteamRuntimeTest.kt", strings_kt]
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
    run = [str(java), "-cp", cp, "com.K1rAQu.Machlator.SteamRuntimeTestKt", str(WORK / "files")]
    env = os.environ.copy()
    env["DYLD_INSERT_LIBRARIES"] = str(dylib)
    env["MLR_FAIL_RENAME_SUFFIXES"] = "/runtime/current"
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run, env=env).returncode


if __name__ == "__main__":
    sys.exit(main())
