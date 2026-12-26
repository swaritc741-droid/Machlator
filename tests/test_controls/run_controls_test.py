#!/usr/bin/env python3
"""PC test of the on-screen controls: layout files, built-in layouts, the editor's undo and snapping, touch handling.

Compiles the Android-free sources of the controls (ControlModel.kt: the layout as data, its JSON and the reading of
older versions; ControlsEngine.kt: what fingers do; KeyMouseLogic.kt: what a connected keyboard and mouse do;
PadMouseLogic.kt: a controller as a mouse and keys; GyroStick.kt: a controller's gyroscope) with tests/test_controls/ControlsTest.kt and runs them on this
machine's JVM. Run it after any change of those files.

Usage: python tests/test_controls/run_controls_test.py [--compile-app]
  --compile-app   also compile every Kotlin source of the app against the Android platform jar, the way
                  tools/build_apk.py does (step 2), and stop there: no dex, no APK, no new version. A check that the
                  launcher and the game screen still build after a change of the controls.
Outputs go to work/test_controls/ (ignored by git).
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import host_load  # noqa: E402
import launcher_strings  # noqa: E402
import toolchain  # noqa: E402

WORK = ROOT / "work" / "test_controls"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
SOURCES = [KT / "ControlModel.kt", KT / "ControlsEngine.kt", KT / "KeyMouseLogic.kt", KT / "PadMouseLogic.kt", KT / "GyroStick.kt",
           KT / "GameProfiles.kt", Path(__file__).resolve().parent / "ControlsTest.kt"]


def compile_app(tc: toolchain.Toolchain) -> None:
    import steam_libs  # the Steam client's jars are on the app's class path (tools/build_apk.py)
    sources = sorted((ROOT / "android-app" / "src" / "main" / "kotlin").rglob("*.kt"))
    # R (R.string / R.plurals of res/values*/strings.xml): the APK build has aapt2 write it; for compiling alone the
    # names are enough.
    r_kt = WORK / "app_R.kt"
    launcher_strings.test_kotlin(r_kt, functions=False)
    sources.append(r_kt)
    jars = steam_libs.for_apk(download=False)
    # The class path goes through an argument file: the compiler's .bat wrapper splits a command line at ";". The sources
    # too: from a checkout with a long path (a git worktree) their names alone were over cmd's 8191 characters.
    def quoted(s: str) -> str:
        return '"' + s.replace("\\", "\\\\") + '"'
    args = WORK / "kotlinc.args"
    args.write_text("\n".join(["-classpath " + quoted(os.pathsep.join([str(tc.platform_jar), *map(str, jars)])),
                               *(quoted(str(s)) for s in sources)]) + "\n", encoding="utf-8")
    cmd = [str(tc.kotlinc), "-jvm-target", "17", f"@{args}", "-d", str(WORK / "app_classes.jar")]
    print(f">> kotlinc: {len(sources)} sources of the app (compile only)", flush=True)
    env = tc.env()
    env.setdefault("JAVA_OPTS", host_load.JAVA_OPTS)  # kotlinc's own 256 MB are too few for the app (as in build_apk.py)
    subprocess.run(cmd, check=True, env=env)
    print("App Kotlin sources compile.")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--compile-app", action="store_true", help="also compile all Kotlin sources of the app (no APK)")
    opts = ap.parse_args()
    host_load.be_gentle()
    tc = toolchain.find(java=True, kotlin=True)
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)

    jar = WORK / "controls_test.jar"
    strings_kt = WORK / "R.kt"  # R.string, str() and the launcher's texts (res/values*/strings.xml)
    launcher_strings.test_kotlin(strings_kt)
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", "-d", str(jar), *[str(s) for s in SOURCES + [strings_kt]]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    run = [str(java), "-cp", f"{jar}{os.pathsep}{tc.kotlin_stdlib}", "com.K1rAQu.Machlator.ControlsTestKt"]
    print(">>", " ".join(run), flush=True)
    code = subprocess.run(run).returncode
    if code != 0:
        return code
    if opts.compile_app:
        compile_app(tc)
    return 0


if __name__ == "__main__":
    sys.exit(main())
