#!/usr/bin/env python3
"""failed atomic writes keep the old settings/controls files (and SettingsFile.merge says false).

Compiles the real android-app SettingsFile.kt, ControlProfiles.kt and ControlModel.kt with
tests/test_overlay/SettingsFileTest.kt, builds tests/test_library/rename_fault.c as a dyld interposition dylib and
runs the test on this machine's JVM with the renames of live.settings and controls.json made to fail. Needs the
Android SDK platform jar for the compile, clang, and macOS.

Usage: python tests/test_overlay/run_settings_file_test.py
Outputs go to work/test_settings_file/ (ignored by git).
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

WORK = ROOT / "work" / "test_settings_file"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
HERE = Path(__file__).resolve().parent
LIBTEST = ROOT / "tests" / "test_library"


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
    jar = WORK / "settings_file_test.jar"
    sources = [KT / "SettingsFile.kt", KT / "ControlProfiles.kt", KT / "ControlModel.kt", HERE / "SettingsFileTest.kt", strings_kt]
    cmd = [str(tc.kotlinc), f"-Djava.io.tmpdir={WORK / 'javatmp'}", "-jvm-target", "17", "-nowarn",
           "-cp", str(tc.platform_jar), "-d", str(jar), *[str(s) for s in sources]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())

    clang = shutil.which("clang")
    if not clang:
        raise SystemExit("clang not found")
    dylib = WORK / "librenamefault.dylib"
    cmd = [clang, "-dynamiclib", "-o", str(dylib), str(LIBTEST / "rename_fault.c")]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True)

    java = tc.java_home / "bin" / "java"
    cp = os.pathsep.join([str(jar), str(tc.kotlin_stdlib), str(tc.platform_jar)])
    run = [str(java), "-cp", cp, "com.K1rAQu.Machlator.SettingsFileTestKt", str(WORK / "files")]
    env = os.environ.copy()
    env["DYLD_INSERT_LIBRARIES"] = str(dylib)
    env["MLR_FAIL_RENAME_SUFFIXES"] = "/live.settings,/controls.json"
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run, env=env).returncode


if __name__ == "__main__":
    sys.exit(main())
