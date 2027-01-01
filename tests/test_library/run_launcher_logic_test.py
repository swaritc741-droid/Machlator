#!/usr/bin/env python3
"""PC test of the launcher's launch-script reading (LaunchScript.kt), per-store installed state (StoreInstalls.kt),
the library's keys (LibraryIds.kt), the words of the running-game notification (RunningGameNotice.kt), the choice
of an update (AppRelease.kt), the order of the library (LibraryOrder.kt), the files for the NPU (NpuFiles.kt, NpuPacks.kt, NfruFile.kt), the connections (Https.kt), the choice of a Steam server (SteamCm.kt), what a
game without Steam's client is told (SteamOffline.kt), the variables field (RuntimeVars.kt)
and the texts for a system that answers in another language (TextTable.kt).

Compiles the Android-free sources with tests/test_library/LauncherLogicTest.kt and runs them on this machine's JVM.
No game files are read: the script samples are in the test. Run after any change of LaunchScript.kt, StoreInstalls.kt,
LibraryIds.kt, RunningGameNotice.kt, AppRelease.kt, NpuFiles.kt, NpuPacks.kt, RuntimeVars.kt, GameOptions.kt,
CarouselMath.kt, PadGeometry.kt, ProcessEnd.kt, RunRecord.kt, NxNativeFiles.kt or TextTable.kt.

Usage: python tests/test_library/run_launcher_logic_test.py
Outputs go to work/test_launcher_logic/ (ignored by git).
"""
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402
import host_load  # noqa: E402
import steam_libs  # noqa: E402
import launcher_strings  # noqa: E402

WORK = ROOT / "work" / "test_launcher_logic"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
SOURCES = [KT / "LaunchScript.kt", KT / "StoreInstalls.kt", KT / "LibraryIds.kt", KT / "RunningGameNotice.kt", KT / "AppRelease.kt",
           KT / "NpuFiles.kt", KT / "NfruFile.kt", KT / "Https.kt", KT / "SteamCm.kt", KT / "SteamHostIdle.kt", KT / "SteamOffline.kt", KT / "NpuPacks.kt", KT / "RuntimeVars.kt", KT / "GameProfiles.kt", KT / "RecordNames.kt", KT / "RecordedHudPlace.kt", KT / "LibraryOrder.kt",
           KT / "GameOptions.kt", KT / "DriverCaches.kt", KT / "CarouselMath.kt", KT / "PadGeometry.kt", KT / "ProcessEnd.kt", KT / "CpuFeatures.kt", KT / "RunRecord.kt", KT / "NxNativeFiles.kt", KT / "TextTable.kt",
           Path(__file__).resolve().parent / "LauncherLogicTest.kt"]


def request_codes_differ() -> None:
    """Two requests with one code: a picked file goes to the other one's handler, which may write over it."""
    users: dict[str, list[str]] = {}
    for f in sorted(KT.glob("*.kt")):
        for name, code in re.findall(r"const val (REQ_\w+) = (\d+)", f.read_text(encoding="utf-8")):
            users.setdefault(code, []).append(f"{f.name}: {name}")
    twice = {code: names for code, names in users.items() if len(names) > 1}
    if twice or not users:
        raise SystemExit(f"FAIL request codes used twice: {twice}" if twice else "FAIL no request codes found")
    print(f"ok   {len(users)} request codes, all different", flush=True)


def main() -> int:
    request_codes_differ()
    host_load.be_gentle()
    tc = toolchain.find()
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    jar = WORK / "launcher_logic_test.jar"
    sep = ";" if sys.platform == "win32" else ":"
    libs = sep.join(str(steam_libs.one(a)) for a in ("xz", "zstd-jni"))  # NpuPacks.kt unpacks with them
    args = WORK / "kotlinc.args"  # kotlinc.bat takes a ";" on its command line for a separator
    args.write_text('-classpath "' + libs.replace("\\", "\\\\") + '"\n', encoding="utf-8")
    strings_kt = WORK / "R.kt"  # R.string, str() and the launcher's texts (RunningGameNotice's words)
    launcher_strings.test_kotlin(strings_kt)
    launcher_strings.write_tables(WORK / "l10n")
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", f"@{args}", "-d", str(jar),
           *[str(s) for s in SOURCES + [strings_kt]]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    l10n = (KT / "L10n.kt").read_text(encoding="utf-8")  # needs Android: only its languages are read
    codes = dict(re.findall(r'const val (\w+) = "([\w-]+)"', l10n))
    languages = [codes[n] for n in re.findall(r"^        (\w+) to \"", l10n, re.M) if n != "AUTO"]
    run = [str(java), f"-Dlauncher.languages={','.join(languages)}", "-cp", f"{jar}{sep}{tc.kotlin_stdlib}{sep}{libs}", "LauncherLogicTestKt", str(WORK / "l10n")]
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run).returncode


if __name__ == "__main__":
    sys.exit(main())
